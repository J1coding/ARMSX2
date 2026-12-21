// GameLibraryLayouts.swift — the library's list, grid and empty layouts
// SPDX-License-Identifier: GPL-3.0+

import SwiftUI

/// Keep the root scroll view mounted with the same identifiers and insets.
/// Only the visible page accepts touch, drag previews and controller scrolling.
@MainActor
enum LibraryPage {
    case root
    case folder(String)

    var isRoot: Bool {
        if case .root = self { return true }
        return false
    }

    var active: Bool {
        let current = GameLibraryModel.shared.arrangement.current
        switch self {
        case .root: return current == nil
        case .folder(let id): return current == id
        }
    }

    var locked: Bool { !active || GameLibraryModel.shared.arrangement.switchingFolder }

    func items(_ editor: LibraryEditSession, _ arrangement: LibraryArrangement) -> [LibraryItem] {
        if case .folder(let id) = self, arrangement.current != id {
            return arrangement.layout.folders[id]?.members.compactMap { key in
                arrangement.lookup[key].map(LibraryItem.game)
            } ?? []
        }
        return editor.items(in: arrangement, root: isRoot)
    }
}

struct GameLibraryListLayout: View {
    let library: GameLibraryModel
    let page: LibraryPage
    let controller: GameLibraryControllerCoordinator
    let style: GameLibraryCardStyle
    let controllerInput: MenuControllerInputRouter?
    let displayedRunningGameName: String?
    let showsPageOwnedLargeTitle: Bool
    let useGamesLogo: Bool
    let hasCustomBackground: Bool

    var body: some View {
        ScrollViewReader { proxy in
            List {
                if controllerInput != nil {
                    ZStack {
                        GameLibraryControllerRightStickTarget(
                            controllerInput: page.locked ? nil : controllerInput,
                            availability: controller.controllerScrollAvailability,
                            axes: .vertical,
                            priority: 10,
                            onReachedLeadingEdge: controller.controllerRightStickReachedTop
                        )
                        Color.clear
                            .id(GameLibraryScrollObserver.topAnchor)
                    }
                    .frame(height: 0)
                    .listRowInsets(EdgeInsets())
                    .listRowSeparator(.hidden)
                    .listRowBackground(Color.clear)
                }
                if showsPageOwnedLargeTitle {
                    EmbeddedMenuLargeTitle(
                        title: controller.settings.localized("Games"),
                        usesARMSX2Logo: useGamesLogo
                    )
                        .listRowInsets(EdgeInsets())
                        .listRowSeparator(.hidden)
                        .listRowBackground(Color.clear)
                }
                if library.games.isEmpty && displayedRunningGameName == nil {
                    GameLibraryEmptyState(controller: controller, controllerInput: controllerInput)
                        .listRowSeparator(.hidden)
                        .listRowBackground(Color.clear)
                }
                if let gameName = displayedRunningGameName {
                    GameLibraryNowRunningSection(
                        controller: controller,
                        title: controller.displayTitle(forRunningName: gameName),
                        coverGame: controller.runningLibraryEntry(for: gameName),
                        controllerInput: controllerInput,
                        opacity: controller.displayedNowRunningCardOpacity,
                        scale: controller.displayedNowRunningCardScale,
                        hasCustomBackground: hasCustomBackground
                    )
                    .id(gameLibraryNowRunningFocusID)
                    .offset(y: style.resolvedGameLibraryVerticalPosition)
                }
                ForEach(page.items(controller.editor, library.arrangement)) { item in
                    GameLibraryControllerFocusScope(
                        focusState: controller.controllerFocusState,
                        gameID: item.id,
                        isEnabled: controllerInput != nil
                    ) { controllerFocused in
                        switch item {
                        case .game(let game):
                            gameRow(
                                game,
                                controllerFocused: controllerFocused,
                                visualEffectsEnabled: true
                            )
                            .gameCardTintMenuBackgroundListRow(
                                true,
                                cornerRadius: style.resolvedGameCardCornerRadius,
                                rowSpacingScale: style.resolvedGameCardGapScale,
                                contentPaddingScale:
                                    style.resolvedGameCardContentPaddingScale,
                                verticalPaddingScale:
                                    style.resolvedGameCardVerticalPaddingScale
                            )
                            // Bind to the complete visible row, not a background UIView
                            // whose scroll ancestor can change when List reuses a cell.
                            .contentShape(Rectangle())
                            .simultaneousGesture(
                                LongPressGesture(minimumDuration: 0.38, maximumDistance: 10)
                                    .onEnded { _ in controller.handleGameCardHold(game) },
                                including: controller.arrangingGames ? .subviews : .all
                            )
                            .accessibilityAction(named: "Game Context Menu") {
                                controller.handleGameCardHold(game)
                            }
                            .modifier(
                                GameLibraryControllerFocusModifier(
                                    isFocused: controllerFocused,
                                    cornerRadius: style.resolvedGameCardCornerRadius,
                                    isFavorite: game.isFavorite,
                                    favoriteGlowEnabled:
                                        style.favoriteGlowEnabled,
                                    isEnabled: controllerInput != nil
                                        || (game.isFavorite
                                            && style
                                                .favoriteGlowEnabled)
                                )
                            )
                        case .folder(let folder, let members):
                            LibraryFolderButton(folder: folder, games: members, arrangement: library.arrangement,
                                height: 87 * style.resolvedGameCardScale * style.resolvedGameCardHeightScale
                                    + 16 * style.resolvedGameCardVerticalPaddingScale, row: true, style: style)
                            .overlay {
                                if controllerFocused { RoundedRectangle(cornerRadius: style.resolvedGameCardCornerRadius).stroke(style.cardFocusedColor, lineWidth: 3) }
                            }
                        }
                    }
                        .modifier(LibraryArrangeTile(item: item, controller: controller, row: true))
                        // List consumes traits on its outer row, not the game or folder inside it.
                        .listRowBackground(Color.clear)
                        .listRowSeparator(.hidden)
                        .listRowInsets(EdgeInsets(top: 6 * style.resolvedGameCardGapScale, leading: 16,
                                                bottom: 6 * style.resolvedGameCardGapScale, trailing: 16))
                        .id(item.id)
                        .offset(y: style.resolvedGameLibraryVerticalPosition)
                        .registerGameLibraryFocusScrollTarget(
                            for: item.id,
                            in: controller.focusScrollCoordinator,
                            isEnabled: page.active && controllerInput != nil
                        )
                }
            }
            .listStyle(.plain)
            .environment(\.defaultMinListRowHeight, 0)
            .contentMargins(.top, 0, for: .scrollContent)
            .scrollIndicators(.hidden)
            .modifier(GameLibraryListTopEdgeEffectModifier())
            .scrollContentBackground(.hidden)
            .scrollDisabled(page.locked)
            .scrollBounceBehavior(.always)
            .trackGameLibraryScrollPhase(library.gameLibraryActivity)
            .animation(controller.reduceMotion ? nil : .snappy(duration: 0.26), value: controller.editor.insertionTarget)
            .transaction { transaction in
                if transaction.isContinuous || library.gameLibraryActivity.isScrolling {
                    transaction.animation = nil
                }
            }
            .background {
                if hasCustomBackground {
                    Color.clear
                } else {
                    LinearGradient(
                        colors: [
                            Color(.systemGroupedBackground),
                            Color(.secondarySystemGroupedBackground),
                        ],
                        startPoint: .top,
                        endPoint: .bottom
                    )
                }
            }
            .overlay {
                GameLibraryScrollObserver(
                    page: page,
                    focusState: controller.controllerFocusState,
                    proxy: proxy,
                    favoriteScrollRequest: controller.favoriteScrollRequest,
                    restoreState: controller.libraryScrollRestoreState,
                    topAlignment: .top,
                    focusScrollCoordinator: controller.focusScrollCoordinator,
                    focusScrollAxis: .vertical
                )
            }
        }
    }

    @ViewBuilder
    private func gameRow(
        _ game: ISOEntry,
        controllerFocused: Bool,
        visualEffectsEnabled: Bool
    ) -> some View {
        let running = library.isRunning(game)
        if controllerInput == nil {
            GameLibraryTouchRow(
                game: game,
                running: running,
                stopping: running && controller.nowRunningRemovalAnimationActive,
                style: style,
                favoriteBounce: controller.favoriteAnimationValues[game.id] ?? 0,
                glowAllowed: !controller.controllerNavigationPresentationActive,
                registry: controller.gameplayLaunchCardRegistry,
                actions: controller
            )
        } else {
            GameLibraryControllerRow(
                game: game,
                running: running,
                stopping: running && controller.nowRunningRemovalAnimationActive,
                style: style,
                favoriteBounce: controller.favoriteAnimationValues[game.id] ?? 0,
                glowAllowed: !controller.controllerNavigationPresentationActive,
                registry: controller.gameplayLaunchCardRegistry,
                actions: controller,
                controllerFocused: controllerFocused,
                visualEffectsEnabled: visualEffectsEnabled
            )
        }
    }
}

struct GameLibraryGridLayout: View {
    let library: GameLibraryModel
    let page: LibraryPage
    let controller: GameLibraryControllerCoordinator
    let style: GameLibraryCardStyle
    let containerSize: CGSize
    let controllerInput: MenuControllerInputRouter?
    let displayedRunningGameName: String?
    let showsPageOwnedLargeTitle: Bool
    let useGamesLogo: Bool
    let hasCustomBackground: Bool

    var body: some View {
        ScrollViewReader { proxy in
            ScrollView {
                LazyVStack(spacing: 16) {
                    if showsPageOwnedLargeTitle {
                        EmbeddedMenuLargeTitle(
                            title: controller.settings.localized("Games"),
                            usesARMSX2Logo: useGamesLogo
                        )
                    }

                    if library.games.isEmpty && displayedRunningGameName == nil {
                        GameLibraryEmptyState(controller: controller, controllerInput: controllerInput)
                            .frame(minHeight: 300)
                    }

                    if let gameName = displayedRunningGameName {
                        GameLibraryNowRunningCard(
                            controller: controller,
                            title: controller.displayTitle(forRunningName: gameName),
                            coverGame: controller.runningLibraryEntry(for: gameName),
                            controllerInput: controllerInput
                        )
                            .id(gameLibraryNowRunningFocusID)
                            .offset(y: style.resolvedGameLibraryVerticalPosition)
                            .isolatedMenuGlassContainer()
                            .padding(.horizontal)
                            .compositingGroup()
                            .scaleEffect(controller.displayedNowRunningCardScale)
                            .opacity(controller.displayedNowRunningCardOpacity)
                            .animation(
                                .smooth(duration: 0.65, extraBounce: 0.04),
                                value: controller.displayedNowRunningCardScale
                            )
                            .animation(.linear(duration: 0.65), value: controller.displayedNowRunningCardOpacity)
                            .transition(.scale(scale: 0.86).combined(with: .opacity))
                    }

                    LazyVGrid(
                        columns: gameGridColumns(for: containerSize.width),
                        spacing: 18 * style.resolvedGameCardGapScale
                    ) {
                        ForEach(page.items(controller.editor, library.arrangement)) { item in
                            GameLibraryControllerFocusScope(
                                focusState: controller.controllerFocusState,
                                gameID: item.id,
                                isEnabled: controllerInput != nil
                            ) { controllerFocused in
                                switch item {
                                case .game(let game):
                                    gameGridCard(
                                        game,
                                        controllerFocused: controllerFocused,
                                        visualEffectsEnabled: true
                                    )
                                case .folder(let folder, let members):
                                    LibraryFolderButton(folder: folder, games: members, arrangement: library.arrangement,
                                        height: style.gameGridCardHeight(controllerOptimized: controllerInput != nil), style: style)
                                    .overlay {
                                        if controllerFocused { RoundedRectangle(cornerRadius: style.resolvedGameCardCornerRadius).stroke(style.cardFocusedColor, lineWidth: 3) }
                                    }
                                }
                            }
                                .modifier(LibraryArrangeTile(item: item, controller: controller))
                                .id(item.id)
                                .offset(y: style.resolvedGameLibraryVerticalPosition)
                                .registerGameLibraryFocusScrollTarget(
                                    for: item.id,
                                    in: controller.focusScrollCoordinator,
                                    isEnabled: page.active && controllerInput != nil
                                )
                        }
                    }
                    // Match the two 16-point margins used by gameGridColumnCount.
                    .padding(.horizontal, 16)
                    .padding(.bottom, 20)
                }
                .background(alignment: .top) {
                    if controllerInput == nil {
                        GameLibraryTouchLongPressLayer(library: library, controller: controller)
                    }
                    if controllerInput != nil {
                        ZStack {
                            GameLibraryControllerRightStickTarget(
                                controllerInput: page.locked ? nil : controllerInput,
                                availability: controller.controllerScrollAvailability,
                                axes: .vertical,
                                priority: 10,
                                onReachedLeadingEdge:
                                    controller.controllerRightStickReachedTop
                            )
                            Color.clear
                                .id(GameLibraryScrollObserver.topAnchor)
                        }
                        .frame(height: 0)
                    }
                }
                .padding(.top, showsPageOwnedLargeTitle ? 0 : 12)
            }
            .contentMargins(.top, 0, for: .scrollContent)
            .scrollIndicators(.hidden)
            .scrollDisabled(page.locked)
            .scrollBounceBehavior(.always)
            .trackGameLibraryScrollPhase(library.gameLibraryActivity)
            .animation(controller.reduceMotion ? nil : .snappy(duration: 0.26), value: controller.editor.insertionTarget)
            .transaction { transaction in
                if transaction.isContinuous || library.gameLibraryActivity.isScrolling {
                    transaction.animation = nil
                }
            }
            .background(
                Group {
                    if hasCustomBackground {
                        Color.clear
                    } else {
                        LinearGradient(
                            colors: [Color(.systemGroupedBackground), Color(.secondarySystemGroupedBackground)],
                            startPoint: .top,
                            endPoint: .bottom
                        )
                    }
                }
            )
            .overlay {
                GameLibraryScrollObserver(
                    page: page,
                    focusState: controller.controllerFocusState,
                    proxy: proxy,
                    favoriteScrollRequest: controller.favoriteScrollRequest,
                    restoreState: controller.libraryScrollRestoreState,
                    topAlignment: .top,
                    focusScrollCoordinator: controller.focusScrollCoordinator,
                    focusScrollAxis: .vertical
                )
            }
        }
    }

    private func gameGridColumns(for containerWidth: CGFloat) -> [GridItem] {
        let minimumCardWidth = 142 * style.resolvedGameCardScale
            * style.resolvedGameCardWidthScale
        return Array(
            repeating: GridItem(
                .flexible(minimum: minimumCardWidth),
                spacing: 14 * style.resolvedGameCardGapScale,
                alignment: .top
            ),
            count: Self.gameGridColumnCount(
                for: containerWidth,
                cardScale: style.resolvedGameCardScale,
                widthScale: style.resolvedGameCardWidthScale,
                gapScale: style.resolvedGameCardGapScale
            )
        )
    }

    static func gameGridColumnCount(
        for containerWidth: CGFloat,
        cardScale: CGFloat,
        widthScale: CGFloat,
        gapScale: CGFloat
    ) -> Int {
        let availableWidth = max(0, containerWidth - 32)
        let minimumCardWidth = 142 * cardScale
            * widthScale
        return max(
            1,
            Int(
                (availableWidth + 14 * gapScale)
                    / (minimumCardWidth + 14 * gapScale)
            )
        )
    }

    @ViewBuilder
    private func gameGridCard(
        _ game: ISOEntry,
        controllerFocused: Bool,
        visualEffectsEnabled: Bool
    ) -> some View {
        let running = library.isRunning(game)
        if controllerInput == nil {
            GameLibraryTouchGridCard(
                game: game,
                running: running,
                stopping: running && controller.nowRunningRemovalAnimationActive,
                style: style,
                favoriteBounce: controller.favoriteAnimationValues[game.id] ?? 0,
                glowAllowed: !controller.controllerNavigationPresentationActive,
                registry: controller.gameplayLaunchCardRegistry,
                actions: controller
            )
        } else {
            GameLibraryControllerGridCard(
                game: game,
                running: running,
                stopping: running && controller.nowRunningRemovalAnimationActive,
                style: style,
                favoriteBounce: controller.favoriteAnimationValues[game.id] ?? 0,
                glowAllowed: !controller.controllerNavigationPresentationActive,
                registry: controller.gameplayLaunchCardRegistry,
                actions: controller,
                controllerFocused: controllerFocused,
                visualEffectsEnabled: visualEffectsEnabled
            )
        }
    }
}

struct GameLibraryEmptyLayout: View {
    let controller: GameLibraryControllerCoordinator
    let containerSize: CGSize
    let controllerInput: MenuControllerInputRouter?
    let showsPageOwnedLargeTitle: Bool
    let useGamesLogo: Bool
    let hasCustomBackground: Bool

    var body: some View {
        ScrollView {
            VStack(spacing: 0) {
                if controllerInput != nil {
                    GameLibraryControllerRightStickTarget(
                        controllerInput: controllerInput,
                        availability: controller.controllerScrollAvailability,
                        axes: .vertical,
                        priority: 10,
                        onReachedLeadingEdge: controller.controllerRightStickReachedTop
                    )
                    .frame(height: 0)
                }
                if showsPageOwnedLargeTitle {
                    EmbeddedMenuLargeTitle(
                        title: controller.settings.localized("Games"),
                        usesARMSX2Logo: useGamesLogo
                    )
                }

                GameLibraryEmptyState(controller: controller, controllerInput: controllerInput)
                    .frame(
                        maxWidth: .infinity,
                        minHeight: max(
                            300,
                            containerSize.height
                                - (showsPageOwnedLargeTitle ? 64 : 0)
                        ),
                        alignment: .center
                    )
            }
        }
        .contentMargins(.top, 0, for: .scrollContent)
        .scrollIndicators(.hidden)
        .scrollDisabled(false)
        .scrollBounceBehavior(.always)
        .background(
            Group {
                if hasCustomBackground {
                    Color.clear
                } else {
                    LinearGradient(
                        colors: [
                            Color(.systemGroupedBackground),
                            Color(.secondarySystemGroupedBackground),
                        ],
                        startPoint: .top,
                        endPoint: .bottom
                    )
                }
            }
        )
    }
}

struct GameLibraryEmptyState: View {
    let controller: GameLibraryControllerCoordinator
    let controllerInput: MenuControllerInputRouter?

    @Environment(\.menuTabIsActive) private var menuTabIsActive

    var body: some View {
        let controllerFocused = menuTabIsActive
            && controllerInput?.isControllerNavigationEnabled == true
            && !controller.controllerFocusReleased
            && controllerInput?.navigationZone == .library

        return VStack(spacing: 16) {
            Image(systemName: "opticaldisc")
                .font(.system(size: 48))
                .foregroundStyle(.secondary)
                .accessibilityHidden(true)
            Text(controller.settings.localized("No Games Found"))
                .font(.title2)
                .fontWeight(.semibold)
            Text(controller.settings.localized("Import PS2 disc images to add them here."))
                .font(.body)
                .foregroundStyle(.secondary)
                .multilineTextAlignment(.center)
            Button {
                controller.openGameImporter()
            } label: {
                MenuImportActionLabel(
                    title: controller.settings.localized("Import Games"),
                    explicitlyFocused: controllerFocused
                )
            }
            .buttonStyle(.plain)
            .focusEffectDisabled()
            .accessibilityAddTraits(controllerFocused ? .isSelected : [])
            .modifier(
                GameLibraryControllerFocusModifier(
                    isFocused: controllerFocused,
                    cornerRadius: 12,
                    isEnabled: controllerInput != nil,
                    performanceOptimized: true,
                    focusedScale: 1
                )
            )
            .controllerNavigationOrbTarget(
                id: "library.import-library.games",
                isActive: controllerFocused,
                palette: .blue,
                inset: 2,
                orbScale: 0.9,
                priority: 10
            )
            Label(controller.settings.localized("External Games are in Settings > Storage"), systemImage: "externaldrive")
                .font(.caption)
                .foregroundStyle(.secondary)
            Text("\(controller.settings.localized("Supported Formats")): ISO, CHD, BIN, CSO, ZSO, GZ, ELF")
                .font(.caption)
                .foregroundStyle(.secondary)
                .multilineTextAlignment(.center)
        }
        .padding()
        .frame(maxWidth: .infinity, minHeight: 240)
        .centredInLeadingPaneOnFold()
    }
}

struct GameLibraryTouchLongPressLayer: View {
    let library: GameLibraryModel
    let controller: GameLibraryControllerCoordinator

    var body: some View {
        GameLibraryTouchLongPressObserver(
            registry: controller.gameplayLaunchCardRegistry,
            onTouchBegan: controller.suppressThemeShortcutForGameCardTouch
        ) { gameID in
            guard let game = library.games.first(where: { $0.id == gameID }) else {
                return
            }
            controller.handleGameCardHold(game)
        }
        .frame(width: 0, height: 0)
    }
}

private struct GameLibraryScrollPhaseModifier: ViewModifier {
    let activity: GameLibraryActivityState
    @Environment(\.menuControllerInputRouter) private var feedback

    @ViewBuilder
    func body(content: Content) -> some View {
        if #available(iOS 18.0, *) {
            content.onScrollPhaseChange { previous, newPhase in
                if previous == .tracking && newPhase == .interacting {
                    feedback?.playTouchHaptics(.move(.down))
                }
                activity.isScrolling = newPhase.isScrolling
            }
        } else {
            content
        }
    }
}

extension View {
    func trackGameLibraryScrollPhase(
        _ activity: GameLibraryActivityState
    ) -> some View {
        modifier(GameLibraryScrollPhaseModifier(activity: activity))
    }
}

private struct GameLibraryListTopEdgeEffectModifier: ViewModifier {
    @ViewBuilder
    func body(content: Content) -> some View {
        if #available(iOS 26.0, *) {
            content.scrollEdgeEffectHidden(true, for: .top)
        } else {
            content
        }
    }
}
