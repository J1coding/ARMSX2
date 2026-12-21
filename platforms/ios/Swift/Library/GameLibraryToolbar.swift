// GameLibraryToolbar.swift — the library's Boot BIOS, Import, Layout and More toolbar items
// SPDX-License-Identifier: GPL-3.0+

import SwiftUI

struct GameLibraryToolbar: ToolbarContent {
    let coordinator: GameLibraryControllerCoordinator
    let library: GameLibraryModel
    @Bindable var appearance: GameLibraryAppearance
    let coverStore: CoverStore
    let settings: SettingsStore
    let logoStore: ARMSX2LogoStore
    let useGamesLogo: Bool
    let libraryIsEmpty: Bool
    let accentColour: Color
    let controllerInput: MenuControllerInputRouter?
    let menuTabIsActive: Bool

    var body: some ToolbarContent {
        ToolbarItem(id: "menu.gamesBrand", placement: .topBarLeading) {
            if useGamesLogo, let image = logoStore.image {
                Button(action: coordinator.performBootBIOSAction) {
                    Image(uiImage: image)
                        .resizable()
                        .interpolation(.high)
                        .scaledToFit()
                        .frame(width: 154, height: 22)
                        .padding(.horizontal, 18)
                        .frame(minHeight: 42)
                        .contentShape(Capsule())
                        .modifier(coordinator.controllerToolbarFocus(
                            .bootBIOS,
                            controllerInput: controllerInput,
                            menuTabIsActive: menuTabIsActive,
                            minimumWidth: 190
                        ))
                }
                .buttonStyle(.plain)
                .accessibilityLabel(settings.localized("Boot BIOS"))
            } else {
                Button(action: coordinator.performBootBIOSAction) {
                    Text(settings.localized("Boot BIOS"))
                        .font(.callout.weight(.semibold))
                        .foregroundStyle(accentColour)
                        .lineLimit(1)
                        .fixedSize(horizontal: true, vertical: false)
                        .modifier(coordinator.controllerToolbarFocus(
                            .bootBIOS,
                            controllerInput: controllerInput,
                            menuTabIsActive: menuTabIsActive,
                            baseHorizontalPadding: 14,
                            minimumWidth: 112
                        ))
                }
                .buttonStyle(.plain)
                .accessibilityLabel(settings.localized("Boot BIOS"))
                .fixedSize()
            }
        }
        ToolbarItem(id: "menu.import", placement: .topBarTrailing) {
            Button {
                coordinator.openGameImporter()
            } label: {
                Image(systemName: "plus")
                    .modifier(coordinator.controllerToolbarFocus(
                        .importGames,
                        controllerInput: controllerInput,
                        menuTabIsActive: menuTabIsActive
                    ))
            }
            .buttonStyle(.plain)
            .accessibilityLabel(settings.localized("Import Games"))
        }
        .prefersVerticalBar()
        ToolbarItem(id: "menu.layout", placement: .topBarTrailing) {
            Menu {
                Button(action: coordinator.selectAlternateLibraryLayout) {
                    Label(settings.localized(appearance.libraryLayout == "grid" ? "Show List" : "Show Grid"),
                          systemImage: appearance.libraryLayout == "grid" ? "list.bullet" : "square.grid.2x2")
                }
                if appearance.libraryLayout == "grid", coordinator.usesLandscapeGameCardScale {
                    Toggle(isOn: Binding(get: { appearance.landscapeCoverFlowEnabled }, set: {
                        appearance.landscapeCoverFlowEnabled = $0
                        if coordinator.arrangingGames { coordinator.layoutHistory.record() }
                    })) {
                        Label(settings.localized("Landscape Cover Flow"), systemImage: "rectangle.landscape.rotate")
                    }
                }
                Divider()
                Button(action: coordinator.presentGameLibraryViewOptions) {
                    Label(settings.localized("Game Library View Options"), systemImage: "slider.horizontal.3")
                }
            } label: {
                Image(systemName: appearance.libraryLayout == "grid" ? "list.bullet" : "square.grid.2x2")
                    .contentTransition(.symbolEffect(.replace))
                    .modifier(coordinator.controllerToolbarFocus(
                        .layout,
                        controllerInput: controllerInput,
                        menuTabIsActive: menuTabIsActive
                    ))
            }
            .buttonStyle(.plain)
            .accessibilityLabel(settings.localized("Library Layout"))
        }
        ToolbarItem(id: "menu.more", placement: .topBarTrailing) {
            Menu {
                Button {
                    coordinator.editor.addFolder()
                } label: {
                    Label(settings.localized("Add Folder"), systemImage: "folder.badge.plus")
                }
                .disabled(!library.arrangement.hasUngroupedGames)
                Button(action: coordinator.showLiveLibraryEditor) {
                    Label(settings.localized("Live Library Layout Editor"), systemImage: "rectangle.and.pencil.and.ellipsis")
                }
                Divider()
                Button {
                    coordinator.presentMenuPanel {
                        coordinator.pendingCoverGameName = nil
                        coordinator.showCoverImporter = true
                    }
                } label: {
                    Label(settings.localized("Import Local Covers"), systemImage: "photo.badge.plus")
                }

                Button {
                    library.downloadMissingCovers()
                } label: {
                    Label(settings.localized("Download Missing Covers"), systemImage: "icloud.and.arrow.down")
                }
                .disabled(coverStore.isDownloadingCovers || libraryIsEmpty)

                Button {
                    coordinator.presentMenuPanel {
                        coordinator.coverTemplateDraft = coverStore.coverURLTemplate
                        coordinator.showCoverTemplateEditor = true
                    }
                } label: {
                    Label(settings.localized("Cover Source"), systemImage: "link")
                }

                Button {
                    coordinator.presentMenuPanel {
                        coverStore.resetCoverURLTemplate()
                    }
                } label: {
                    Label(settings.localized("Reset Cover Template"), systemImage: "arrow.counterclockwise")
                }
                Divider()
                Button {
                    library.loadGames(forceMetadataRefresh: true)
                } label: {
                    Label(settings.localized("Refresh"), systemImage: "arrow.clockwise")
                }
            } label: {
                Image(systemName: "ellipsis")
                    .modifier(coordinator.controllerToolbarFocus(
                        .more,
                        controllerInput: controllerInput,
                        menuTabIsActive: menuTabIsActive
                    ))
            }
            .buttonStyle(.plain)
            .accessibilityLabel(settings.localized("More"))
        }
    }
}

/// Sits outside the scrolling glass group, so showing tools doesn't reflow the cards.
struct LibraryLayoutControls: View {
    let controller: GameLibraryControllerCoordinator
    let logoAvailable: Bool
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    @Environment(\.menuTabBarContentMargin) private var tabBarMargin
    @State private var previewStarted = false
    @State private var requestedSize = CGSize(width: 364, height: 430)
    @State private var resizeOrigin: CGRect?
    @State private var placement = UnitPoint.bottomTrailing
    @GestureState private var translation = CGSize.zero
    private var motion: Animation? { reduceMotion ? nil : .snappy(duration: 0.26) }

    var body: some View {
        let editor = controller.editor
        GeometryReader { proxy in
            if editor.active && editor.folderDraft == nil {
                let bounds = proxy.size
                let panelSize = clamped(requestedSize, in: bounds)
                let height = editor.showsLayoutTools ? panelSize.height : min(52, bounds.height)
                let travel = CGSize(width: max(0, bounds.width - panelSize.width),
                                    height: max(0, bounds.height - height))
                LiveLibraryPanel(controller: controller, landscape: controller.usesLandscapeGameCardScale,
                                 logoAvailable: logoAvailable, drag: move(in: travel),
                                 resize: resize(in: bounds, from: panelSize))
                    .frame(width: panelSize.width, height: height)
                    .offset(x: min(travel.width, max(0, placement.x * travel.width + translation.width)),
                            y: min(travel.height, max(0, placement.y * travel.height + translation.height)))
                    .transition(.opacity)
            }
        }
        .padding(.horizontal, 8)
        .padding(.bottom, max(0, tabBarMargin) + (controller.library.arrangement.current == nil ? 8 : 60))
        .opacity(editor.isDragging || controller.gameLibraryViewOptionsPresented ? 0 : 1)
        .allowsHitTesting(editor.active && editor.folderDraft == nil && !editor.isDragging && !controller.gameLibraryViewOptionsPresented)
        .animation(motion, value: editor.isDragging)
        .animation(motion, value: editor.active)
        .task(id: controller.library.arrangement.items.isEmpty) {
            guard !previewStarted, !controller.library.arrangement.items.isEmpty,
                  ProcessInfo.processInfo.arguments.contains("-previewLibraryArrange") else { return }
            previewStarted = true
            controller.showLiveLibraryEditor()
        }
    }

    private func clamped(_ size: CGSize, in bounds: CGSize) -> CGSize {
        CGSize(width: max(0, min(bounds.width, max(300, size.width))),
               height: max(0, min(bounds.height, max(210, size.height))))
    }

    // The upper-left grip expands toward the free space above the dock.
    private func resize(in bounds: CGSize, from size: CGSize) -> some Gesture {
        DragGesture(minimumDistance: 2, coordinateSpace: .global)
            .onChanged { value in
                let start = resizeOrigin ?? CGRect(
                    x: placement.x * (bounds.width - size.width),
                    y: placement.y * (bounds.height - size.height),
                    width: size.width, height: size.height
                )
                resizeOrigin = start
                let resized = clamped(CGSize(width: start.width - value.translation.width,
                                             height: start.height - value.translation.height), in: bounds)
                requestedSize = resized
                // Hold the opposite corner in place until the grip reaches a screen edge.
                let dx = bounds.width - resized.width
                let dy = bounds.height - resized.height
                placement = UnitPoint(x: dx > 0 ? max(0, min(1, (start.maxX - resized.width) / dx)) : 1,
                                      y: dy > 0 ? max(0, min(1, (start.maxY - resized.height) / dy)) : 1)
            }
            .onEnded { _ in resizeOrigin = nil }
    }

    // Preserve the relative docking position across rotation and panel collapse.
    private func move(in travel: CGSize) -> some Gesture {
        DragGesture(minimumDistance: 3, coordinateSpace: .global)
            .updating($translation) { value, offset, _ in offset = value.translation }
            .onEnded { value in
                if travel.width > 0 {
                    placement.x = min(1, max(0, placement.x + value.translation.width / travel.width))
                }
                if travel.height > 0 {
                    placement.y = min(1, max(0, placement.y + value.translation.height / travel.height))
                }
            }
    }
}

struct LibraryResizeAnchor: Identifiable {
    let id: String
    let bounds: Anchor<CGRect>
}

struct LibraryResizeAnchors: PreferenceKey {
    static var defaultValue: [LibraryResizeAnchor] { [] }
    static func reduce(value: inout [LibraryResizeAnchor], nextValue: () -> [LibraryResizeAnchor]) {
        value.append(contentsOf: nextValue())
    }
}

// Resolve only the materialized tiles, above the card glass. No scroll positions
// are published back to the model or retained after the editor closes.
struct LibraryResizeOverlay: View {
    let controller: GameLibraryControllerCoordinator
    let anchors: [LibraryResizeAnchor]
    @Environment(\.layoutDirection) private var direction

    var body: some View {
        GeometryReader { proxy in
            ForEach(anchors) { anchor in
                let frame = proxy[anchor.bounds]
                let arrangement = controller.library.arrangement
                LibraryItemMenu(key: anchor.id, arrangement: arrangement, editor: controller.editor) {
                    guard let game = arrangement.lookup[anchor.id] else { return }
                    controller.setArranging(false)
                    controller.openControllerContextMenu(for: game)
                }
                .position(x: direction == .rightToLeft ? frame.maxX - 22 : frame.minX + 22,
                          y: frame.minY + 22)
                LibraryCardResizeHandle(
                    scale: controller.appearance.activeGameCardScaleBinding(isLandscape: controller.usesLandscapeGameCardScale),
                    finished: controller.layoutHistory.record
                )
                .position(x: direction == .rightToLeft ? frame.minX + 22 : frame.maxX - 22,
                          y: frame.maxY - 22)
            }
        }
        .clipped()
    }
}

struct LibraryCardResizeHandle: View {
    @Binding var scale: Double
    var finished: () -> Void = {}
    @Environment(\.layoutDirection) private var direction
    @GestureState private var dragging = false
    @State private var start: Double?

    var body: some View {
        Image(systemName: "arrow.up.left.and.arrow.down.right")
            .flipsForRightToLeftLayoutDirection(true)
            .font(.system(size: 14, weight: .bold))
            .frame(width: 30, height: 30)
            .foregroundStyle(.primary)
            .glassSurface(interactive: true, cornerRadius: 15)
            .scaleEffect(dragging ? 1.1 : 1)
            .frame(width: 44, height: 44)
            .contentShape(Rectangle())
            .highPriorityGesture(resize)
            .onChange(of: dragging) { _, active in
                if !active { finishResize() }
            }
            .onDisappear { finishResize() }
            .accessibilityLabel("Resize library cards")
            .accessibilityValue(scale.formatted(.percent.precision(.fractionLength(0))))
            .accessibilityAdjustableAction { adjustment in
                switch adjustment {
                case .increment: update(scale + 0.05)
                case .decrement: update(scale - 0.05)
                @unknown default: break
                }
                finished()
            }
    }

    private func finishResize() {
        guard start != nil else { return }
        start = nil
        finished()
    }

    private var resize: some Gesture {
        // Global displacement stays stable when the grid changes its column count.
        DragGesture(minimumDistance: 2, coordinateSpace: .global)
            .updating($dragging) { _, active, _ in active = true }
            .onChanged { drag in
                let origin = start ?? scale
                if start == nil { start = origin }
                let dx = direction == .rightToLeft ? -drag.translation.width : drag.translation.width
                update(origin + Double(dx + drag.translation.height) / 320)
            }
            .onEnded { _ in finishResize() }
    }

    private func update(_ value: Double) {
        let next = min(1.32, max(0.72, (value * 100).rounded() / 100))
        guard next != scale else { return }
        var transaction = Transaction(animation: nil)
        transaction.isContinuous = true
        withTransaction(transaction) { scale = next }
    }
}

#Preview("Resize library cards") {
    @Previewable @State var scale = 1.0
    HStack {
        ForEach([Color.indigo, .cyan], id: \.self) { color in
            RoundedRectangle(cornerRadius: 18).fill(color.gradient)
                .frame(width: 122 * scale, height: 190 * scale)
                .overlay { Text(scale.formatted(.percent)).bold() }
                .overlay(alignment: .bottomTrailing) { LibraryCardResizeHandle(scale: $scale) }
        }
    }
}
