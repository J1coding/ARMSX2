// GameLibraryControllerCoordinator+Menus.swift — toolbar commands, View Options and the More menu
// SPDX-License-Identifier: GPL-3.0+

import SwiftUI

extension GameLibraryControllerCoordinator {
    func handleControllerToolbarCommand(
        _ command: MenuControllerCommand
    ) {
        let actions = GameLibraryControllerToolbarAction.allCases
        guard let index = actions.firstIndex(
            of: controllerToolbarFocusState.selectedAction
        ) else {
            controllerToolbarFocusState.selectedAction = .importGames
            return
        }

        switch command {
        case .left:
            let next = max(actions.startIndex, index - 1)
            guard next != index else {
                controllerInput?.playFeedback(.boundary)
                return
            }
            controllerToolbarFocusState.selectedAction = actions[next]
            controllerInput?.playFeedback(.move(.left))
        case .right:
            let next = min(actions.index(before: actions.endIndex), index + 1)
            guard next != index else {
                controllerInput?.playFeedback(.boundary)
                return
            }
            controllerToolbarFocusState.selectedAction = actions[next]
            controllerInput?.playFeedback(.move(.right))
        case .down, .downLeft, .downRight:
            controllerInput?.setNavigationZone(.library)
            if !library.games.isEmpty || displayedRunningGameName != nil {
                // In landscape the visual entry point is the centered cover,
                // not the first model item (which is normally offscreen).
                _ = selectInitialControllerGame(preferLast: usesLandscapeCoverFlow)
            } else {
                controllerNavigationActive = true
                controllerSelectedGameID = nil
            }
            controllerInput?.playFeedback(.move(.down))
        case .up, .upLeft, .upRight:
            // Holding Up while entering the toolbar must terminate here. If it
            // re-enters the last card, the controller repeat loops through the
            // entire library instead of leaving the top controls selected.
            controllerInput?.playFeedback(.boundary)
        case .activate:
            let action = controllerToolbarFocusState.selectedAction
            performControllerToolbarAction(action)
            controllerInput?.playFeedback(.activate)
        case .back:
            controllerInput?.setNavigationZone(.library)
            controllerInput?.playFeedback(.back)
        case .toggleFavorite, .showContextMenu, .previousTab, .nextTab:
            break
        }
    }

    func handleEmptyLibraryControllerCommand(
        _ command: MenuControllerCommand
    ) {
        switch command {
        case .activate:
            openGameImporter()
            controllerInput?.playFeedback(.destination)
        case .up, .upLeft, .upRight, .back:
            controllerInput?.setNavigationZone(.topToolbar)
            controllerInput?.playFeedback(command == .back ? .back : .move(.up))
        case .down, .downLeft, .downRight:
            controllerInput?.setNavigationZone(.tabBar)
            controllerInput?.playFeedback(.move(.down))
        case .left, .right, .toggleFavorite, .showContextMenu:
            controllerInput?.playFeedback(.boundary)
        case .previousTab, .nextTab:
            break
        }
    }

    private func performControllerToolbarAction(
        _ action: GameLibraryControllerToolbarAction
    ) {
        switch action {
        case .bootBIOS:
            performBootBIOSAction()
        case .importGames:
            openGameImporter()
        case .layout:
            selectAlternateLibraryLayout()
        case .more:
            presentControllerMoreMenu()
        }
    }

    func presentGameLibraryViewOptions() {
        gameLibraryViewOptionsPreview = nil
        // Cancel should preserve live edits made before opening the full panel,
        // even if the device rotates while the panel is visible.
        gameLibraryViewOptionsBaseline = LibraryLayoutState()
        gameLibraryViewOptionsPresented = true
        MenuAudioPackManager.shared.playEvent(.contextMenu)
    }

    func cancelGameLibraryViewOptions() {
        closeGameLibraryViewOptions(restoringBaseline: true)
    }

    func applyGameLibraryViewOptions() {
        closeGameLibraryViewOptions(restoringBaseline: false)
    }

    private func closeGameLibraryViewOptions(restoringBaseline: Bool) {
        guard gameLibraryViewOptionsPresented else { return }
        if restoringBaseline { gameLibraryViewOptionsBaseline?.restore() }
        else { layoutHistory.record() }
        gameLibraryViewOptionsPreview = nil
        gameLibraryViewOptionsBaseline = nil
        gameLibraryViewOptionsPresented = false
        MenuAudioPackManager.shared.playEvent(.return)
    }

    var controllerMoreMenuActions: [ControllerNavigationAlertAction] {
        var actions = [
            ControllerNavigationAlertAction(id: "live-layout", title: settings.localized("Live Library Layout Editor"),
                                            systemImage: "rectangle.and.pencil.and.ellipsis"),
            ControllerNavigationAlertAction(id: "view-options", title: settings.localized("Game Library View Options"),
                                            systemImage: "slider.horizontal.3"),
            ControllerNavigationAlertAction(
                id: "import-local-covers",
                title: settings.localized("Import Local Covers"),
                systemImage: "photo.badge.plus"
            ),
        ]
        if library.arrangement.hasUngroupedGames {
            actions.insert(ControllerNavigationAlertAction(id: "add-folder", title: settings.localized("Add Folder"),
                                                           systemImage: "folder.badge.plus"), at: 0)
        }
        if !library.games.isEmpty {
            actions.insert(ControllerNavigationAlertAction(id: "arrange", title: settings.localized(arrangingGames ? "Apply" : "Arrange Game Library"),
                                                           systemImage: "rectangle.3.group"), at: 0)
        }
        if appearance.libraryLayout == "grid", usesLandscapeGameCardScale {
            actions.insert(ControllerNavigationAlertAction(id: "landscape-cover-flow",
                title: settings.localized("Landscape Cover Flow") + (appearance.landscapeCoverFlowEnabled ? "  ✓" : "")), at: 1)
        }
        if !coverStore.isDownloadingCovers && !library.games.isEmpty {
            actions.append(
                ControllerNavigationAlertAction(
                    id: "download-missing-covers",
                    title: settings.localized("Download Missing Covers"),
                    systemImage: "icloud.and.arrow.down"
                )
            )
        }
        actions.append(
            contentsOf: [
                ControllerNavigationAlertAction(
                    id: "cover-source",
                    title: settings.localized("Cover Source"),
                    systemImage: "link"
                ),
                ControllerNavigationAlertAction(
                    id: "reset-cover-template",
                    title: settings.localized("Reset Cover Template"),
                    systemImage: "arrow.counterclockwise"
                ),
                ControllerNavigationAlertAction(
                    id: "refresh-library",
                    title: settings.localized("Refresh"),
                    systemImage: "arrow.clockwise"
                ),
            ]
        )
        return actions
    }

    private func presentControllerMoreMenu() {
        controllerMoreMenuSelectedIndex = 0
        controllerMoreMenuPresented = true
    }

    func dismissControllerMoreMenu(playsFeedback: Bool = true) {
        guard controllerMoreMenuPresented else { return }
        controllerMoreMenuPresented = false
        controllerMoreMenuSelectedIndex = 0
        if playsFeedback {
            controllerInput?.playFeedback(.back)
        }
    }

    func handleControllerMoreMenuCommand(
        _ command: MenuControllerCommand
    ) {
        let actions = controllerMoreMenuActions
        switch command {
        case .up, .upLeft, .upRight:
            let next = max(0, controllerMoreMenuSelectedIndex - 1)
            guard next != controllerMoreMenuSelectedIndex else {
                controllerInput?.playFeedback(.boundary)
                return
            }
            controllerMoreMenuSelectedIndex = next
            controllerInput?.playFeedback(.move(.up))
        case .down, .downLeft, .downRight:
            let next = min(
                actions.count - 1,
                controllerMoreMenuSelectedIndex + 1
            )
            guard next != controllerMoreMenuSelectedIndex else {
                controllerInput?.playFeedback(.boundary)
                return
            }
            controllerMoreMenuSelectedIndex = next
            controllerInput?.playFeedback(.move(.down))
        case .activate:
            performControllerMoreMenuAction(controllerMoreMenuSelectedIndex)
        case .back, .showContextMenu:
            dismissControllerMoreMenu()
        case .left, .right, .toggleFavorite:
            controllerInput?.playFeedback(.boundary)
        case .previousTab, .nextTab:
            break
        }
    }

    func performControllerMoreMenuAction(_ index: Int) {
        let actions = controllerMoreMenuActions
        guard actions.indices.contains(index) else { return }
        dismissControllerMoreMenu(playsFeedback: false)
        switch actions[index].id {
        case "arrange":
            setArranging(!arrangingGames)
        case "add-folder":
            editor.addFolder()
        case "live-layout":
            showLiveLibraryEditor()
        case "view-options":
            presentGameLibraryViewOptions()
        case "landscape-cover-flow":
            appearance.landscapeCoverFlowEnabled.toggle()
            if arrangingGames { layoutHistory.record() }
            controllerInput?.playFeedback(.toggle(isOn: appearance.landscapeCoverFlowEnabled))
        case "import-local-covers":
            presentMenuPanel { [self] in
                pendingCoverGameName = nil
                showCoverImporter = true
            }
            controllerInput?.playFeedback(.contextMenu)
        case "download-missing-covers":
            library.downloadMissingCovers()
            controllerInput?.playFeedback(.activate)
        case "cover-source":
            presentMenuPanel { [self] in
                coverTemplateDraft = coverStore.coverURLTemplate
                showCoverTemplateEditor = true
            }
            controllerInput?.playFeedback(.contextMenu)
        case "reset-cover-template":
            presentMenuPanel { [self] in
                coverStore.resetCoverURLTemplate()
            }
            controllerInput?.playFeedback(.activate)
        case "refresh-library":
            library.loadGames(forceMetadataRefresh: true)
            controllerInput?.playFeedback(.activate)
        default:
            break
        }
    }

    func selectAlternateLibraryLayout() {
        appearance.libraryLayout = appearance.libraryLayout == "grid" ? "list" : "grid"
        if arrangingGames { layoutHistory.record() }
    }

    func showLiveLibraryEditor() {
        setArranging(true)
        editor.showsLayoutTools = true
    }
}
