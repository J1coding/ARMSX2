// GameLibraryCoverContents.swift — what the library's view options, context menu and skin chooser covers show
// SPDX-License-Identifier: GPL-3.0+

import SwiftUI

struct GameLibraryViewOptionsCover: View {
    let controller: GameLibraryControllerCoordinator
    let appearance: GameLibraryAppearance
    let tabBar: MenuTabBarAppearance
    let settings: SettingsStore
    let logoStore: ARMSX2LogoStore
    let controllerInput: MenuControllerInputRouter?

    var body: some View {
        ZStack {
            GameLibraryForegroundPanel(
                maximumWidth: 520,
                maximumHeight: 600,
                isContentVisible:
                    controller.gameLibraryViewOptionsPreview == nil,
                onDismiss: controller.applyGameLibraryViewOptions
            ) {
                GameLibraryViewOptionsPanel(
                    controllerInput: controllerInput,
                    orientationTitle: settings.localized(
                        controller.usesLandscapeGameCardScale
                            ? "Landscape"
                            : "Portrait"
                    ),
                    groups: LibraryLayoutMetric.groups(appearance: appearance, tabBar: tabBar,
                                                       landscape: controller.usesLandscapeGameCardScale),
                    bottomNavigationTabBarShowsLabels:
                        tabBar.activeBottomNavigationTabBarShowsLabelsBinding(isLandscape: controller.usesLandscapeGameCardScale),
                    hideGamesScreenTitle:
                        appearance.activeHideGamesScreenTitleBinding(isLandscape: controller.usesLandscapeGameCardScale),
                    useGamesLogo: appearance.activeUseGamesLogoBinding(isLandscape: controller.usesLandscapeGameCardScale),
                    logoAvailable: logoStore.hasLogo,
                    hideGameName: appearance.activeHideGameNameBinding(isLandscape: controller.usesLandscapeGameCardScale),
                    hideGameInfo: appearance.activeHideGameInfoBinding(isLandscape: controller.usesLandscapeGameCardScale),
                    hideFavoriteButton:
                        appearance.activeHideFavoriteButtonBinding(isLandscape: controller.usesLandscapeGameCardScale),
                    hideRegionFlag: appearance.activeHideRegionFlagBinding(isLandscape: controller.usesLandscapeGameCardScale),
                    singleLineGameNames:
                        appearance.activeSingleLineGameNamesBinding(isLandscape: controller.usesLandscapeGameCardScale),
                    hideRunningIndicator:
                        appearance.activeHideRunningIndicatorBinding(isLandscape: controller.usesLandscapeGameCardScale),
                    onPreviewChanged: {
                        controller.gameLibraryViewOptionsPreview = $0
                    },
                    onReset: {
                        appearance.resetActiveGameLibraryViewOptions(
                            isLandscape: controller.usesLandscapeGameCardScale
                        )
                    },
                    onCancel: controller.cancelGameLibraryViewOptions,
                    onApply: controller.applyGameLibraryViewOptions
                )
            }

            if let preview = controller.gameLibraryViewOptionsPreview {
                ThemePaletteEditorSliderReadout(
                    title: preview.title,
                    value: preview.value
                )
                .transition(
                    .opacity.combined(
                        with: .scale(
                            scale: 0.96,
                            anchor: .topTrailing
                        )
                    )
                )
            }
        }
        .onDisappear { controller.gameLibraryViewOptionsPreview = nil }
    }
}

struct GameLibrarySkinGallery: View {
    let controller: GameLibraryControllerCoordinator
    let controllerInput: MenuControllerInputRouter?
    var body: some View {
        if let pending = controller.pendingAutomaticCustomSkinLaunch {
            let launching = pending.purpose == .gameLaunch
            let suppress = Binding(
                get: { controller.pendingAutomaticCustomSkinLaunch?.doNotShowAgain ?? false },
                set: { controller.pendingAutomaticCustomSkinLaunch?.doNotShowAgain = $0 }
            )
            VirtualPadSkinGallery(
                controllerInput: controllerInput, gameName: pending.game.displayName,
                proposals: pending.proposals, selectedID: pending.proposal.skinID,
                layout: Binding(
                    get: { controller.pendingAutomaticCustomSkinLaunch?.setCustomLayout ?? false },
                    set: { controller.pendingAutomaticCustomSkinLaunch?.setCustomLayout = $0 }
                ),
                suppressPrompt: launching ? suppress : nil,
                onSelect: { choice in
                    guard let index = pending.proposals.firstIndex(where: { $0.skinID == choice.skinID }) else { return }
                    controller.pendingAutomaticCustomSkinLaunch?.selectedProposalIndex = index
                },
                apply: { controller.completeAutomaticCustomSkinLaunch(apply: true) },
                close: { controller.cancelAutomaticCustomSkinLaunch(playsReturnSound: true) },
                skip: launching ? { controller.completeAutomaticCustomSkinLaunch(apply: false) } : nil
            )
        }
    }
}

struct VirtualPadSkinGallery: View {
    let controllerInput: MenuControllerInputRouter?
    let gameName: String
    let proposals: [AutomaticCustomSkinProposal]
    let selectedID: String
    let layout: Binding<Bool>
    var suppressPrompt: Binding<Bool>? = nil
    let onSelect: (AutomaticCustomSkinProposal) -> Void
    let apply: () -> Void
    let close: () -> Void
    var skip: (() -> Void)? = nil
    private var cancelTitle: String { skip == nil ? "Cancel" : "Cancel and Launch" }
    private func cancel() { (skip ?? close)() }
    @Environment(\.uiAccentColour) private var accent
    @State private var settings = SettingsStore.shared

    var body: some View {
        GameLibraryForegroundPanel(maximumWidth: 720, maximumHeight: 720, onDismiss: close) {
            NavigationStack {
                ScrollView {
                    VStack(alignment: .leading, spacing: 12) {
                        Text(gameName)
                            .font(.headline)
                            .accessibilityAddTraits(.isHeader)
                        Toggle(settings.localized("Set Custom Layout"), isOn: layout)
                            .controllerAccessibilityToggleTarget(id: "library.skin.layout",
                                label: settings.localized("Set Custom Layout"), isOn: layout)
                        if let suppressPrompt {
                            Toggle(settings.localized("Do not show this again"), isOn: suppressPrompt)
                        }
                        LazyVGrid(columns: [GridItem(.adaptive(minimum: 155, maximum: 310), spacing: 12)], spacing: 12) {
                            ForEach(proposals, id: \.skinID) { proposal in
                                skinTile(proposal, isSelected: selectedID == proposal.skinID)
                            }
                        }
                    }
                    .padding(16)
                }
                .toolbarBackground(.hidden, for: .navigationBar)
                .navigationTitle(settings.localized("Virtual Pad Skin"))
                .navigationBarTitleDisplayMode(.inline)
                .toolbar {
                    ToolbarItem(placement: .cancellationAction) {
                        Button(settings.localized(cancelTitle), action: cancel)
                            .controllerAccessibilityActionTarget(id: "library.skin.cancel",
                                label: settings.localized(cancelTitle), action: cancel)
                    }
                    ToolbarItem(placement: .confirmationAction) {
                        Button(settings.localized("Apply"), action: apply)
                            .controllerAccessibilityActionTarget(id: "library.skin.apply",
                                label: settings.localized("Apply"), action: apply)
                    }
                }
            }
            .clearNavigationContainerBackground()
            .glassSurface(clear: false, cornerRadius: 26)
            .controllerAccessibilityNavigation(controllerInput: controllerInput,
                scopeKey: "library.skin.gallery", priority: 640,
                onBack: { close(); return true })
        }
    }

    private func skinTile(_ proposal: AutomaticCustomSkinProposal, isSelected: Bool) -> some View {
        let select = { onSelect(proposal) }
        return Button(action: select) {
            VStack(alignment: .leading, spacing: 6) {
                artwork(proposal)
                    .frame(maxWidth: .infinity)
                    .aspectRatio(2.05, contentMode: .fit)
                    .clipped()
                    .accessibilityHidden(true)
                HStack {
                    Text(proposal.skinName)
                        .font(.subheadline.weight(.semibold))
                        .lineLimit(2, reservesSpace: true)
                        .frame(maxWidth: .infinity, alignment: .leading)
                    if isSelected { Image(systemName: "checkmark.circle.fill").foregroundStyle(accent) }
                    else if proposal.isCatalogListing { Image(systemName: "icloud.and.arrow.down").foregroundStyle(.secondary) }
                }
            }
            .padding(8)
            .background(.primary.opacity(0.07), in: .rect(cornerRadius: 14))
            .overlay {
                RoundedRectangle(cornerRadius: 14).strokeBorder(isSelected ? accent : .clear, lineWidth: 2)
            }
            .contentShape(.rect)
        }
        .buttonStyle(.plain)
        .accessibilityAddTraits(isSelected ? .isSelected : [])
        .controllerAccessibilityActionTarget(id: "library.skin.\(proposal.skinID)", label: proposal.skinName, action: select)
    }

    @ViewBuilder private func artwork(_ proposal: AutomaticCustomSkinProposal) -> some View {
        if let descriptor = VPadSkinLibraryStore.shared.descriptor(id: proposal.skinID) {
            ControllerSkinArtworkPreview(descriptor: descriptor)
        } else if let url = AutomaticCustomSkinManager.shared.previewURL(for: proposal) {
            AsyncImage(url: url) { phase in
                if let image = phase.image { image.resizable().scaledToFit() }
                else { Image(systemName: "gamecontroller").font(.title2) }
            }
        } else {
            Image(systemName: "gamecontroller").font(.title2)
        }
    }
}

struct GameLibraryContextMenuCover: View {
    let controller: GameLibraryControllerCoordinator
    let library: GameLibraryModel
    let controllerInput: MenuControllerInputRouter?

    var body: some View {
        GameLibraryControllerContextMenuPresenter(
            state: controller.controllerContextMenuState
        ) { gameID, section, selectedAction in
            if let game = library.games.first(where: { $0.id == gameID }) {
                ControllerGameContextMenu(
                    game: game,
                    controllerInput: controllerInput,
                    sectionTitle: controller.controllerContextMenuTitle(
                        for: section
                    ),
                    items: controller.controllerContextMenuItems(
                        for: game,
                        section: section
                    ),
                    selectedAction: selectedAction,
                    isGameRunning: library.isRunning(game),
                    showsInlineAddOns: section == .root && controller.settings.appearance.showGameAddOnsInContextMenu,
                    onAddOnDetailChanged: { controller.contextAddOnDetailOpen = $0 },
                    onPlayOrStop: {
                        controller.deferControllerContextMenuSelection(
                            .playOrStop,
                            for: game
                        )
                    },
                    onSelect: { action in
                        controller.performControllerContextMenuAction(
                            action,
                            for: game
                        )
                    },
                    onDismiss: {
                        controller.closeControllerContextMenu()
                    }
                )
                .isolatedMenuGlassContainer()
                .onDisappear { controller.contextAddOnDetailOpen = false }
            }
        }
    }
}

struct GameLibraryAutomaticSkinCover: View {
    let controller: GameLibraryControllerCoordinator
    let settings: SettingsStore
    let kind: GameLibraryControllerAlertKind

    var body: some View {
        let usesDefaultText = settings.appearance.controllerUIThemePreset == .defaultTheme
        ControllerNavigationAlert(
            title: controller.controllerAlertTitle(for: kind),
            titleColour: usesDefaultText ? .white : settings.appearance.controllerContextMenuColor,
            contentColour: usesDefaultText ? .white : settings.appearance.controllerContextMenuColor,
            secondaryContentColour: usesDefaultText ? .white : settings.appearance.controllerContextMenuSecondaryColor,
            detailValueColour: usesDefaultText
                ? settings.appearance.controllerNavigationAccentColor
                : nil,
            previewImageURL:
                controller.controllerAlertPreviewImageURL(for: kind),
            previewSkinDescriptor:
                controller.controllerAlertPreviewSkinDescriptor(for: kind),
            previewAccessibilityLabel:
                controller.controllerAlertPreviewAccessibilityLabel(for: kind),
            details: controller.controllerAlertDetails(for: kind),
            emphasizesPreview: true,
            // Match the library Per-Game Settings command deck:
            // regular Liquid Glass remains readable over every
            // game cover and does not create a clear tinted slab.
            usesClearGlass: false,
            usesLargeLandscapePanel: true,
            // The library chooser keeps its existing typography
            // and controls, but no longer consumes Per-Game
            // Settings-sized space around them.
            usesCompactPreviewPanel: true,
            showsActionButtonBackgrounds: true,
            dimsBackground: false,
            message: controller.controllerAlertMessage(for: kind),
            actions: controller.controllerAlertActions(for: kind),
            selectedIndex: controller.controllerAlertSelectedIndex,
            onSelect: { index in
                controller.performControllerAlertAction(index, for: kind)
            },
            onDismiss: {
                controller.cancelAutomaticCustomSkinLaunch(
                    playsReturnSound: true
                )
            }
        )
        .onAppear {
            // A focused library row can survive under the cover, so the
            // chooser always starts at its first control.
            controller.controllerAlertSelectedIndex = 0
        }
        .contextMenuPanelTextAppearance()
    }
}
