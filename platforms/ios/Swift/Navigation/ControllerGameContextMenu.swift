// ControllerGameContextMenu.swift — controller-navigable game actions
// SPDX-License-Identifier: GPL-3.0+

import SwiftUI
import Foundation

enum GameLibraryControllerMenuSection: Equatable {
    case root
    case covers
    case gameData
}

enum GameLibraryControllerMenuAction: String, Identifiable, Equatable {
    case playOrStop
    case gameInfo
    case perGameSettings
    case downloadHDTextures
    case perGameShaders
    case perGameCustomSkin
    case editTouchLayout
    case macroStudio
    case discPath
    case cheatsAndPatches
    case ps2Saves
    case covers
    case gameData
    case downloadCover
    case chooseCoverPhoto
    case chooseCoverFile
    case chooseCoverOnline
    case removeCover
    case clearGameCache
    case deleteGameData
    case compressToCHD
    case deleteGame
    case rename
    case gameAddOns

    var id: String { rawValue }
}

struct GameLibraryControllerMenuItem: Identifiable, Equatable {
    let action: GameLibraryControllerMenuAction
    let title: String
    let systemImage: String
    var showsDisclosure = false
    var isDestructive = false

    var id: GameLibraryControllerMenuAction { action }
}

struct ControllerGameContextMenu: View {
    let game: ISOEntry
    let controllerInput: MenuControllerInputRouter?
    let sectionTitle: String
    let items: [GameLibraryControllerMenuItem]
    let selectedAction: GameLibraryControllerMenuAction?
    let isGameRunning: Bool
    let showsInlineAddOns: Bool
    let onAddOnDetailChanged: (Bool) -> Void
    @State private var addOnDetailOpen = false
    @State private var addOnBusy = false
    @State private var downloads = GameAddOnCatalog()
    @State private var dragOffset: CGSize = .zero
    @State private var pullingVertically = false
    @State private var scrollRegion = CGRect.zero
    @State private var scrollEdges: Edge.Set = []
    @State private var exiting = false
    let onPlayOrStop: () -> Void
    let onSelect: (GameLibraryControllerMenuAction) -> Void
    let onDismiss: () -> Void

    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    @Environment(\.verticalSizeClass) private var verticalSizeClass
    @Environment(\.uiContextMenuColour) private var contentTextColour
    @Environment(\.uiContextMenuSecondaryColour) private var secondaryTextColour
    @Environment(\.uiContextMenuFocusedColour) private var focusedTextColour
    @Environment(\.uiAccentColour) private var accentColour
    @Environment(\.uiCriticalTextColour) private var criticalTextColour
    @Environment(\.menuControllerInputRouter) private var environmentControllerInput

    private var feedbackInput: MenuControllerInputRouter? {
        controllerInput ?? environmentControllerInput
    }

    var body: some View {
        GeometryReader { proxy in
            let isCompact = verticalSizeClass == .compact || proxy.size.height < 500
            let bookFold = proxy.activeFold(book: true)
            let tabletopFold = proxy.activeFold(book: false)
            let panelWidth = min(
                isCompact ? 390 : 440,
                max(280, proxy.size.width - 24),
                (bookFold?.minX ?? .infinity) - 32
            )
            // The reader ignores the safe area, so the home indicator inset comes from the window.
            let bottomInset = UIApplication.shared.appWindowScene?.windows.first?.safeAreaInsets.bottom ?? 0
            let bandHeight = tabletopFold.map { max(0, proxy.size.height - bottomInset - 8 - ($0.maxY + 8)) }
            let rowHeight: CGFloat = isCompact ? 42 : 46
            let rowSpacing: CGFloat = isCompact ? 5 : 7
            let estimatedItemsHeight = CGFloat(items.count) * rowHeight
                + CGFloat(max(0, items.count - 1)) * rowSpacing
            let availableItemsHeight = max(
                rowHeight,
                proxy.size.height - (isCompact ? 132 : 230)
            )
            let menuHeight = showsInlineAddOns ? availableItemsHeight : min(estimatedItemsHeight, availableItemsHeight)

            ZStack {
                // Keep the modal hit shield, but do not tint the library. The
                // regular-glass window is the only visible context surface.
                Color.clear
                    .ignoresSafeArea()
                    .contentShape(Rectangle())

                OverlayPanelScaffold(usesRegularGlass: true) {
                    VStack(alignment: .leading, spacing: isCompact ? 7 : 14) {
                        header(isCompact: isCompact)
                        Divider()
                        menuItems(maxHeight: menuHeight, isCompact: isCompact)
                    }
                    .padding(isCompact ? 11 : 18)
                }
                .frame(width: panelWidth)
                .frame(maxHeight: bandHeight)
                .offset(dragOffset)
                .opacity(exiting ? 0 : 1)
                .environment(\.clearLiquidGlassUIEnabled, false)
                .padding(.vertical, tabletopFold == nil ? (isCompact ? 6 : 21) : 0)
                .padding(.top, tabletopFold.map { $0.maxY + 8 } ?? 0)
                .transition(
                    reduceMotion
                        ? .opacity
                        : .scale(scale: 0.92).combined(with: .opacity)
                )
                .frame(
                    maxWidth: .infinity,
                    maxHeight: .infinity,
                    alignment: tabletopFold == nil ? .center : .top
                )
                .centredInLeadingPaneOnFold()
            }
            .contentShape(Rectangle())
            .simultaneousGesture(swipeToDismiss(in: proxy.size))
        }
        // The tab bar shortens the library, so expand into the safe area first or
        // a compact landscape menu centres on the library instead of the screen.
        .ignoresSafeArea(.container, edges: .all)
        .zIndex(10_000)
        .preferredColorScheme(.dark)
        .environment(\.clearLiquidGlassUIEnabled, false)
        .accessibilityElement(children: .contain)
        .accessibilityLabel("Context Menu for \(game.displayName)")
        .accessibilityAddTraits(.isModal)
        .task(id: CatalogDisc(game), priority: .utility) {
            guard items.contains(where: { $0.action == .cheatsAndPatches }) else { return }
            let disc = CatalogDisc(game)
            await downloads.scan(.init(discs: [disc: game.metadata[.title] ?? ""], retry: downloads.retry))
        }
        .task(id: CatalogDisc(game), priority: .utility) {
            guard items.contains(where: { $0.action == .ps2Saves }) else { return }
            await downloads.checkSaves(for: PS2SaveCatalog.serial(CatalogDisc(game).serial))
        }
        .accessibilityAction(.escape) {
            feedbackInput?.playFeedback(.back)
            dismissMenu()
        }
        .controllerAccessibilityNavigation(
            controllerInput: controllerInput, isActive: showsInlineAddOns && !addOnDetailOpen,
            scopeKey: "library.context.inline-addons", priority: 630,
            onBack: { dismissMenu(); return true },
            onContextMenu: { _ in dismissMenu(); return true },
            preferredInitialFocusLabel: "context.gameInfo"
        )
        .onAppear {
            // Presentation itself is tactile even when a long press came from
            // a separate UIKit gesture recognizer. Audio stays at the state
            // transition so the menu cannot play twice.
            feedbackInput?.playTouchHaptics(.contextMenu)
        }
    }

    private func swipeToDismiss(in size: CGSize) -> some Gesture {
        DragGesture(minimumDistance: 12, coordinateSpace: .global)
            .onChanged { drag in
                guard !addOnBusy, !addOnDetailOpen, !exiting else { return }
                let delta = drag.translation
                if !pullingVertically {
                    guard abs(delta.height) > abs(delta.width) * 1.25 else { return }
                    // A list drag may dismiss only if it starts at the outward edge.
                    if scrollRegion.contains(drag.startLocation) {
                        let edge: Edge.Set = delta.height > 0 ? .top : .bottom
                        guard scrollEdges.contains(edge), abs(delta.height) < 32 else { return }
                    }
                    pullingVertically = true
                }
                dragOffset = CGSize(width: 0, height: delta.height)
            }
            .onEnded { drag in
                let vertical = pullingVertically && abs(drag.translation.height) > abs(drag.translation.width)
                pullingVertically = false
                let amount = dragOffset.height
                let projected = drag.predictedEndTranslation.height
                guard vertical, !addOnBusy, !addOnDetailOpen, !exiting,
                      abs(amount) > 76 || (abs(amount) > 22 && abs(projected) > 145) else {
                    withAnimation(.snappy(duration: 0.25)) { dragOffset = .zero }
                    return
                }
                feedbackInput?.playTouchHaptics(.back)
                withAnimation(.easeOut(duration: 0.18)) {
                    exiting = true
                    if !reduceMotion {
                        dragOffset = CGSize(width: 0, height: amount < 0 ? -size.height : size.height)
                    }
                } completion: { dismissMenu() }
            }
    }

    private func dismissMenu() {
        if !addOnBusy && !addOnDetailOpen { onDismiss() }
    }

    private func header(isCompact: Bool) -> some View {
        let coverWidth: CGFloat = isCompact ? 36 : 54
        let coverHeight: CGFloat = isCompact ? 54 : 81
        let playOrStopSelected = controllerInput?.hasConnectedController == true
            && controllerInput?.isControllerNavigationEnabled == true
            && selectedAction == .playOrStop

        return HStack(spacing: isCompact ? 10 : 14) {
            CoverThumbnailView(
                gameName: game.name,
                coverURL: game.coverURL,
                coverSignature: game.coverSignature,
                width: coverWidth,
                height: coverHeight
            )

            VStack(alignment: .leading, spacing: isCompact ? 2 : 4) {
                if !sectionTitle.isEmpty {
                    Text(sectionTitle)
                        .font((isCompact ? Font.caption2 : .caption).weight(.semibold))
                        .foregroundStyle(secondaryTextColour)
                        .textCase(.uppercase)
                }
                Text(game.displayName)
                    .font(
                        isCompact
                            ? .headline.weight(.bold)
                            : .title3.weight(.bold)
                    )
                    .foregroundStyle(accentColour)
                    .lineLimit(isCompact ? 1 : 2)
                Text("\(formatLabel)  \(game.sizeLabel)")
                    .font(isCompact ? .caption2 : .caption)
                    .foregroundStyle(secondaryTextColour)
            }
            .frame(maxWidth: .infinity, alignment: .leading)

            let playLabel = settingsLocalized(isGameRunning ? "Stop" : "Play")
            Button(action: activatePlayOrStop) {
                VStack(spacing: isCompact ? 2 : 5) {
                    Image(
                        systemName: isGameRunning
                            ? "stop.fill"
                            : "play.fill"
                    )
                        .font(isCompact ? .callout.weight(.bold) : .title3.weight(.bold))
                    Text(
                        settingsLocalized(isGameRunning ? "Stop" : "Play")
                    )
                        .font((isCompact ? Font.caption2 : .caption).weight(.semibold))
                }
                .foregroundStyle(isGameRunning ? criticalTextColour : accentColour)
                .frame(width: coverWidth, height: coverHeight)
                .background {
                    RoundedRectangle(cornerRadius: isCompact ? 9 : 12, style: .continuous)
                        .fill(Color.black.opacity(playOrStopSelected ? 0.32 : 0.20))
                }
                .controllerFocusBoxPresentation(
                    isVisible: playOrStopSelected,
                    cornerRadius: isCompact ? 9 : 12
                )
                .contentShape(RoundedRectangle(cornerRadius: isCompact ? 9 : 12))
            }
            .buttonStyle(.plain)
            .focusEffectDisabled()
            .controllerNavigationOrbTarget(
                id: "context.play-or-stop",
                isActive: playOrStopSelected,
                palette: isGameRunning ? .red : .blue,
                inset: 2,
                orbScale: isCompact ? 0.74 : 0.86,
                priority: 100
            )
            .accessibilityLabel(playLabel)
            .controllerAccessibilityActionTarget(
                id: "context.play-or-stop", label: playLabel,
                action: activatePlayOrStop
            )
            .disabled(addOnBusy)
        }
    }

    private func activatePlayOrStop() {
        guard !addOnBusy else { return }
        feedbackInput?.playFeedback(.activate)
        onPlayOrStop()
    }

    private func settingsLocalized(_ text: String) -> String {
        SettingsStore.shared.localized(text)
    }

    private var formatLabel: String {
        let fileExtension = (game.name as NSString).pathExtension.uppercased()
        return fileExtension.isEmpty ? "FILE" : fileExtension
    }

    private func menuItems(maxHeight: CGFloat, isCompact: Bool) -> some View {
        ScrollViewReader { proxy in
            ScrollView {
                VStack(spacing: isCompact ? 3 : 7) {
                    ControllerRightStickScrollTarget(
                        controllerInput: controllerInput,
                        axes: .vertical,
                        manualCaptureOwner:
                            MenuControllerNavigationCaptureOwner.gameLibraryPresentation,
                        priority: 100,
                        pointsPerSecond: 680
                    )
                    .frame(height: 0)
                    ForEach(items) { item in
                        menuRow(item, isCompact: isCompact)
                            .id(item.action)
                    }
                    if showsInlineAddOns {
                        Divider().padding(.vertical, 5)
                        Text(settingsLocalized("Game Add-ons"))
                            .font(.headline)
                            .foregroundStyle(contentTextColour)
                            .frame(maxWidth: .infinity, alignment: .leading)
                            .accessibilityAddTraits(.isHeader)
                        GameAddOnSections(game: game, downloadsInline: true, onDetailChanged: { showing in
                            addOnDetailOpen = showing
                            onAddOnDetailChanged(showing)
                        }, onBusyChanged: { addOnBusy = $0 })
                        .frame(maxWidth: .infinity, alignment: .leading)
                        .padding(.horizontal, isCompact ? 6 : 10)
                        .padding(.bottom, 10)
                    }
                }
            }
            .frame(maxHeight: maxHeight)
            .onGeometryChange(for: CGRect.self) { $0.frame(in: .global) } action: { scrollRegion = $0 }
            .modifier(MenuScrollEdges(edges: $scrollEdges))
            .scrollIndicators(.visible)
            .onChange(of: selectedAction) { _, action in
                guard let action else { return }
                withAnimation(.snappy(duration: 0.22)) {
                    proxy.scrollTo(action, anchor: .center)
                }
            }
        }
    }

    private func downloadCount(_ action: GameLibraryControllerMenuAction) -> String? {
        switch action {
        case .cheatsAndPatches: GameDownloadCounts(game: game, addOns: downloads).codes
        case .ps2Saves: GameDownloadCounts(game: game, addOns: downloads).saves
        case .downloadHDTextures: GameDownloadCounts(game: game, addOns: downloads).textures
        default: nil
        }
    }

    private func menuRow(
        _ item: GameLibraryControllerMenuItem,
        isCompact: Bool
    ) -> some View {
        // Navigation is on before a controller connects; only a real one shows focus.
        let isSelected = controllerInput?.hasConnectedController == true
            && controllerInput?.isControllerNavigationEnabled == true
            && item.action == selectedAction

        let activate = {
            guard !addOnBusy else { return }
            feedbackInput?.playFeedback(item.showsDisclosure ? .destination : .activate)
            onSelect(item.action)
        }
        return Button(action: activate) {
            HStack(spacing: isCompact ? 9 : 12) {
                Image(systemName: item.systemImage)
                    .frame(width: isCompact ? 18 : 22)
                    .foregroundStyle(
                        item.isDestructive ? criticalTextColour : accentColour
                    )
                Text(item.title)
                    .font((isCompact ? Font.callout : .body).weight(isSelected ? .semibold : .regular))
                    .frame(maxWidth: .infinity, alignment: .leading)
                if let count = downloadCount(item.action) {
                    Text(verbatim: count)
                        .font(.footnote.bold().monospacedDigit())
                        .contentTransition(.numericText())
                        .padding(.horizontal, 9).padding(.vertical, 4)
                        .background(accentColour.opacity(0.22), in: .capsule)
                        .fixedSize()
                }
                if item.showsDisclosure {
                        Image(systemName: "chevron.right")
                            .font(.caption.weight(.semibold))
                            .foregroundStyle(accentColour)
                        .accessibilityHidden(true)
                }
            }
            .foregroundStyle(
                item.isDestructive
                    ? criticalTextColour
                    : (isSelected ? focusedTextColour : contentTextColour)
            )
            .padding(.horizontal, isCompact ? 10 : 14)
            .frame(minHeight: isCompact ? 42 : 46)
            .contentShape(Rectangle())
            .background {
                RoundedRectangle(cornerRadius: isCompact ? 11 : 14, style: .continuous)
                    .fill(isSelected ? Color.black.opacity(0.28) : .clear)
            }
            .controllerFocusBoxPresentation(
                isVisible: isSelected,
                cornerRadius: isCompact ? 11 : 14
            )
            .scaleEffect(isSelected && !reduceMotion ? 1.008 : 1)
            .shadow(
                color: .black.opacity(isSelected ? 0.12 : 0),
                radius: isSelected ? 4 : 0,
                y: isSelected ? 2 : 0
            )
            .animation(
                reduceMotion
                    ? .linear(duration: 0.1)
                    : .smooth(duration: 0.2, extraBounce: 0.04),
                value: isSelected
            )
        }
        .buttonStyle(.plain)
        .focusEffectDisabled()
        .disabled(addOnBusy)
        .controllerAccessibilityActionTarget(id: "context.\(item.action.rawValue)",
            label: item.title, action: activate)
        .accessibilityAddTraits(isSelected ? .isSelected : [])
        // Read the final button bounds after its focus transform. Anchoring
        // inside the label omitted Button/List adjustments and displaced the
        // orbit from the row that actually receives controller activation.
        .controllerNavigationOrbTarget(
            id: "context.\(item.action.rawValue)",
            isActive: isSelected,
            palette: item.isDestructive ? .red : .blue,
            inset: 2,
            orbScale: isCompact ? 0.74 : 0.86,
            priority: 100
        )
    }
}

private struct MenuScrollEdges: ViewModifier {
    @Binding var edges: Edge.Set

    func body(content: Content) -> some View {
        if #available(iOS 18, *) {
            content.onScrollGeometryChange(for: Edge.Set.self) { scroll in
                var result: Edge.Set = []
                if scroll.contentOffset.y <= -scroll.contentInsets.top + 1 { result.insert(.top) }
                if scroll.contentOffset.y + scroll.containerSize.height >= scroll.contentSize.height + scroll.contentInsets.bottom - 1 {
                    result.insert(.bottom)
                }
                return result
            } action: { _, next in edges = next }
        } else {
            content
        }
    }
}

