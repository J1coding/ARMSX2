// GameLibraryViewOptionsPanel.swift — The library's View Options panel and its slider rows
// SPDX-License-Identifier: GPL-3.0+

import SwiftUI

struct GameLibraryViewOptionsPreview: Equatable {
    let title: String
    let value: String
}

/// Both editors use the same ranges and orientation-specific bindings.
struct LibraryLayoutMetric: Identifiable {
    let id: String
    let title: String
    let value: Binding<Double>
    let range: ClosedRange<Double>
    let step: Double
    let points: Bool

    func format(_ number: Double) -> String {
        points ? "\(Int(number.rounded())) pt" : "\(Int((number * 100).rounded()))%"
    }

    @MainActor
    static func groups(appearance: GameLibraryAppearance, tabBar: MenuTabBarAppearance,
                       landscape: Bool) -> [LibraryMetricGroup] {
        func metric(_ id: String, _ title: String, _ value: Binding<Double>,
                    _ range: ClosedRange<Double>, _ step: Double = 0.01, points: Bool = false) -> Self {
            Self(id: "library.options." + id, title: SettingsStore.shared.localized(title),
                 value: value, range: range, step: step, points: points)
        }
        return [
            LibraryMetricGroup(title: "Card Layout", metrics: [
                metric("card-size", "Card Size",
                       appearance.activeGameCardScaleBinding(isLandscape: landscape), 0.72...1.32),
                metric("card-width", "Card Width",
                       appearance.activeGameCardWidthScaleBinding(isLandscape: landscape), 0.70...1.40),
                metric("card-height", "Card Height",
                       appearance.activeGameCardHeightScaleBinding(isLandscape: landscape), 0.70...1.40),
                metric("vertical-position", "Game Library Vertical Position",
                       appearance.activeGameLibraryVerticalPositionBinding(isLandscape: landscape), -160...160, 1, points: true),
                metric("spacing", "Card Spacing",
                       appearance.activeGameCardGapScaleBinding(isLandscape: landscape), 0.65...2),
                metric("glass-padding", "Glass Padding Width",
                       appearance.activeGameCardContentPaddingScaleBinding(isLandscape: landscape), 0...2),
                metric("glass-padding-height", "Glass Padding Height",
                       appearance.activeGameCardVerticalPaddingScaleBinding(isLandscape: landscape), 0...2),
                metric("content-spacing", "Content Spacing",
                       appearance.activeGameCardTextSpacingScaleBinding(isLandscape: landscape), 0...2),
                metric("card-corners", "Card Corners",
                       appearance.activeGameCardCornerRadiusBinding(isLandscape: landscape), 6...34, 1, points: true),
                metric("cover-corners", "Cover Corners",
                       appearance.activeGameCoverCornerRadiusBinding(isLandscape: landscape), 0...28, 1, points: true),
            ]),
            LibraryMetricGroup(title: "Cover Appearance", metrics: [
                metric("cover-shadow", "Cover Shadow",
                       appearance.activeGameCoverShadowStrengthBinding(isLandscape: landscape), 0...2, 0.02),
                metric("cover-opacity", "Cover Opacity",
                       appearance.activeGameCoverOpacityBinding(isLandscape: landscape), 0.35...1),
            ]),
            LibraryMetricGroup(title: "Text Size", metrics: [
                metric("game-name-size", "Game Name Size",
                       appearance.activeGameNameTextScaleBinding(isLandscape: landscape), 0.75...1.5),
                metric("game-info-size", "Game Info Size",
                       appearance.activeGameInfoTextScaleBinding(isLandscape: landscape), 0.75...1.5),
            ]),
            LibraryMetricGroup(title: "Bottom Navigation Tab Bar", metrics: [
                metric("tab-bar-height", "Bottom Navigation Tab Bar Height",
                       tabBar.activeBottomNavigationTabBarHeightBinding(isLandscape: landscape), 42...100, 1, points: true),
                metric("tab-bar-icon-size", "Tab Bar Icon Size",
                       tabBar.activeBottomNavigationTabBarIconScaleBinding(isLandscape: landscape), 0.75...1.5),
                metric("tab-bar-label-size", "Tab Bar Label Size",
                       tabBar.activeBottomNavigationTabBarLabelScaleBinding(isLandscape: landscape), 0.75...1.5),
                metric("tab-bar-clearance", "Tab Bar Bottom Clearance",
                       tabBar.activeBottomNavigationTabBarClearanceBinding(isLandscape: landscape), -32...32, 1, points: true),
            ]),
        ]
    }
}

struct LibraryMetricGroup: Identifiable {
    let title: String
    let metrics: [LibraryLayoutMetric]
    var id: String { title }
}

struct GameLibraryViewOptionsPanel: View {
    let controllerInput: MenuControllerInputRouter?
    let orientationTitle: String
    let groups: [LibraryMetricGroup]
    @Binding var bottomNavigationTabBarShowsLabels: Bool
    @Binding var hideGamesScreenTitle: Bool
    @Binding var useGamesLogo: Bool
    let logoAvailable: Bool
    @Binding var hideGameName: Bool
    @Binding var hideGameInfo: Bool
    @Binding var hideFavoriteButton: Bool
    @Binding var hideRegionFlag: Bool
    @Binding var singleLineGameNames: Bool
    @Binding var hideRunningIndicator: Bool
    let onPreviewChanged: (GameLibraryViewOptionsPreview?) -> Void
    let onReset: () -> Void
    let onCancel: () -> Void
    let onApply: () -> Void

    @Environment(\.uiAccentColour) private var accentColour
    @State private var settings = SettingsStore.shared
    @State private var menuAppearance = SettingsStore.shared.appearance
    @State private var previewEndTask: Task<Void, Never>?
    @State private var showsResetConfirmation = false
    @State private var resetFeedbackVisible = false
    @State private var resetFeedbackTask: Task<Void, Never>?

    private let targetOrder = [
        "library.options.inline-add-ons",
        "library.options.hide-title",
        "library.options.use-logo",
        "library.options.hide-name",
        "library.options.hide-info",
        "library.options.hide-favorite",
        "library.options.hide-region",
        "library.options.single-line",
        "library.options.hide-running",
        "library.options.card-size",
        "library.options.card-width",
        "library.options.card-height",
        "library.options.vertical-position",
        "library.options.spacing",
        "library.options.glass-padding",
        "library.options.glass-padding-height",
        "library.options.content-spacing",
        "library.options.card-corners",
        "library.options.cover-corners",
        "library.options.cover-shadow",
        "library.options.cover-opacity",
        "library.options.game-name-size",
        "library.options.game-info-size",
        "library.options.tab-bar-height",
        "library.options.tab-bar-icon-size",
        "library.options.tab-bar-label-size",
        "library.options.tab-bar-clearance",
        "library.options.tab-bar-labels",
        "library.options.reset",
        "library.options.cancel",
        "library.options.apply",
    ]

    var body: some View {
        ZStack {
            Color.clear
                .glassSurface(
                    clear: false,
                    cornerRadius: 26
                )

            VStack(spacing: 10) {
                HStack(spacing: 12) {
                    Text(settings.localized("Game Library View Options"))
                        .font(.headline)
                        .lineLimit(1)

                    Spacer(minLength: 8)

                    Text(orientationTitle)
                        .font(.caption.weight(.semibold))
                        .padding(.horizontal, 12)
                        .frame(height: 30)
                        .glassSurface(
                            tint: accentColour.opacity(0.10),
                            clear: false,
                            cornerRadius: 15
                        )
                }
                .padding(.horizontal, 4)

                ScrollView {
                    // Keep this small modal form mounted as one semantic graph.
                    // Recycling the first Visible Content row while seeking back
                    // from Bottom Navigation stranded Up on an offscreen target.
                    VStack(spacing: 10) {
                        glassSection(settings.localized("Game Context Menu")) {
                            Toggle(settings.localized("Game Add-ons on Game Context Menu"),
                                   isOn: $menuAppearance.showGameAddOnsInContextMenu)
                                .controllerAccessibilityToggleTarget(
                                    id: "library.options.inline-add-ons",
                                    label: settings.localized("Game Add-ons on Game Context Menu"),
                                    isOn: $menuAppearance.showGameAddOnsInContextMenu
                                )
                        }
                        glassSection(settings.localized("Visible Content")) {
                        optionToggle(
                            settings.localized("Hide Games Screen Title"),
                            id: "library.options.hide-title",
                            isOn: $hideGamesScreenTitle
                        )
                        optionToggle(
                            settings.localized("Use Logo"),
                            id: "library.options.use-logo",
                            isOn: $useGamesLogo,
                            isEnabled: logoAvailable
                        )
                        optionToggle(
                            settings.localized("Hide Game Name"),
                            id: "library.options.hide-name",
                            isOn: $hideGameName
                        )
                        optionToggle(
                            settings.localized("Hide Game Info"),
                            id: "library.options.hide-info",
                            isOn: $hideGameInfo
                        )
                        optionToggle(
                            settings.localized("Hide Favorite Button"),
                            id: "library.options.hide-favorite",
                            isOn: $hideFavoriteButton
                        )
                        optionToggle(
                            settings.localized("Hide Region Flag"),
                            id: "library.options.hide-region",
                            isOn: $hideRegionFlag
                        )
                        optionToggle(
                            settings.localized("Single-Line Game Names"),
                            id: "library.options.single-line",
                            isOn: $singleLineGameNames
                        )
                        optionToggle(
                            settings.localized("Hide Running Indicator"),
                            id: "library.options.hide-running",
                            isOn: $hideRunningIndicator
                        )
                    }

                        ForEach(groups) { group in
                            glassSection(settings.localized(group.title)) {
                                ForEach(group.metrics) { metric in
                                    ExperimentalLibrarySliderRow(
                                        id: metric.id, title: metric.title, value: metric.value,
                                        range: metric.range, step: metric.step, format: metric.format,
                                        onPreview: updateSliderPreview
                                    )
                                }
                                if group.title == "Bottom Navigation Tab Bar" {
                                    optionToggle(settings.localized("Show Tab Labels"),
                                                 id: "library.options.tab-bar-labels",
                                                 isOn: $bottomNavigationTabBarShowsLabels)
                                }
                            }
                        }
                    }
                    .padding(.vertical, 2)
                }
                .scrollIndicators(.visible)

                actionBar
            }
            .padding(14)
        }
        .contextMenuPanelTextAppearance()
        .controllerAccessibilityNavigation(
            controllerInput: controllerInput,
            isActive: true,
            scopeKey: "game-library.view-options.\(orientationTitle)",
            priority: 420,
            orbStyle: .plain,
            onBack: {
                onApply()
                return true
            },
            usesExplicitTargetGeometryOnly: true,
            focusScrollBehavior: .maintainWithinViewport,
            scrollAnimationDuration: 0.16,
            focusTopAlignmentMargin: 72,
            focusBottomAlignmentMargin: 72,
            preferredInitialFocusLabel: targetOrder.first,
            declaredTargetOrder: targetOrder
        )
        .background {
            ControllerRightStickScrollTarget(
                controllerInput: controllerInput,
                axes: .vertical,
                priority: 430,
                isEnabled: true,
                searchesNearbyScrollViews: true
            )
            .allowsHitTesting(false)
        }
        .onDisappear {
            previewEndTask?.cancel()
            previewEndTask = nil
            resetFeedbackTask?.cancel()
            resetFeedbackTask = nil
            onPreviewChanged(nil)
        }
        .controllerPrompt(
            settings.localized("Reset Game Library View Options?"),
            isPresented: $showsResetConfirmation,
            message: settings.localized(
                "This restores the current orientation's card layout and visible content options to their defaults."
            ),
            actions: [
                .cancel,
                .init(title: settings.localized("Reset"), isDestructive: true, run: performReset),
            ]
        )
    }

    private func glassSection<Content: View>(
        _ title: String,
        @ViewBuilder content: () -> Content
    ) -> some View {
        VStack(alignment: .leading, spacing: 8) {
            Text(title)
                .font(.caption.weight(.semibold))
                .foregroundStyle(.secondary)
                .textCase(.uppercase)
            content()
        }
        .padding(12)
        .frame(maxWidth: .infinity, alignment: .leading)
        .glassSurface(
            clear: false,
            cornerRadius: 18
        )
    }

    private var actionBar: some View {
        HStack(spacing: 10) {
            actionButton(
                settings.localized(
                    resetFeedbackVisible ? "Restored" : "Reset"
                ),
                systemImage: resetFeedbackVisible
                    ? "checkmark.circle.fill"
                    : "arrow.counterclockwise",
                id: "library.options.reset",
                action: { showsResetConfirmation = true }
            )
            actionButton(
                settings.localized("Cancel"),
                systemImage: "xmark",
                id: "library.options.cancel",
                action: onCancel
            )
            actionButton(
                settings.localized("Apply"),
                systemImage: "checkmark",
                id: "library.options.apply",
                isProminent: true,
                action: onApply
            )
        }
    }

    private func actionButton(
        _ title: String,
        systemImage: String,
        id: String,
        isProminent: Bool = false,
        action: @escaping () -> Void
    ) -> some View {
        Button(action: action) {
            Label(title, systemImage: systemImage)
                .font(.subheadline.weight(.semibold))
                .lineLimit(1)
                .frame(maxWidth: .infinity)
                .frame(height: 38)
                .contentShape(Rectangle())
        }
        .buttonStyle(.plain)
        .foregroundStyle(isProminent ? accentColour : Color.primary)
        .glassSurface(
            tint: isProminent ? accentColour.opacity(0.16) : nil,
            interactive: true,
            clear: false,
            cornerRadius: 19
        )
        .controllerAccessibilityActionTarget(
            id: id,
            label: title,
            action: action
        )
    }

    private func updateSliderPreview(
        _ title: String,
        _ value: String
    ) {
        previewEndTask?.cancel()
        previewEndTask = nil
        withAnimation(.easeOut(duration: 0.12)) {
            onPreviewChanged(
                GameLibraryViewOptionsPreview(title: title, value: value)
            )
        }

        // Hiding the popup can stop Slider from sending its final editing-ended
        // callback, so every movement rearms one inactivity deadline and the
        // popup returns a second after touch or controller adjustment stops.
        previewEndTask = Task { @MainActor in
            try? await Task.sleep(for: .seconds(1))
            guard !Task.isCancelled else { return }
            withAnimation(.easeOut(duration: 0.18)) {
                onPreviewChanged(nil)
            }
            previewEndTask = nil
        }
    }

    @MainActor
    private func performReset() {
        onReset()
        resetFeedbackTask?.cancel()
        withAnimation(.easeOut(duration: 0.18)) {
            resetFeedbackVisible = true
        }
        announceSettingsResetSuccess(
            settings.localized("Game Library View Options Restored"),
            controllerInput: controllerInput
        )
        resetFeedbackTask = Task { @MainActor in
            try? await Task.sleep(for: .seconds(2.4))
            guard !Task.isCancelled else { return }
            withAnimation(.easeIn(duration: 0.18)) {
                resetFeedbackVisible = false
            }
            resetFeedbackTask = nil
        }
    }

    private func optionToggle(
        _ title: String,
        id: String,
        isOn: Binding<Bool>,
        isEnabled: Bool = true
    ) -> some View {
        let previewingBinding = Binding(
            get: { isOn.wrappedValue },
            set: { newValue in
                guard isOn.wrappedValue != newValue else { return }
                isOn.wrappedValue = newValue
                updateSliderPreview(
                    title,
                    settings.localized(newValue ? "On" : "Off")
                )
            }
        )
        return Toggle(title, isOn: previewingBinding)
            .controllerAccessibilityToggleTarget(
                id: id,
                label: title,
                isOn: previewingBinding
            )
            .disabled(!isEnabled)
    }
}

struct ExperimentalLibrarySliderRow: View {
    let id: String
    let title: String
    @Binding var value: Double
    let range: ClosedRange<Double>
    let step: Double
    let format: (Double) -> String
    let onPreview: (_ title: String, _ value: String) -> Void

    @State private var isTouchEditing = false

    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            HStack {
                Text(title)
                Spacer()
                Text(format(value))
                    .foregroundStyle(.secondary)
                    .monospacedDigit()
            }
            Slider(
                value: previewingValue,
                in: range,
                step: step,
                onEditingChanged: touchEditingChanged
            )
        }
        .controllerAccessibilityAdjustableTarget(
            id: id,
            label: title,
            value: format(value),
            onActivate: {},
            onIncrement: { adjust(by: step) },
            onDecrement: { adjust(by: -step) }
        )
    }

    private func adjust(by delta: Double) {
        let next = min(max(value + delta, range.lowerBound), range.upperBound)
        guard next != value else { return }
        value = next
        onPreview(title, format(next))
    }

    private var previewingValue: Binding<Double> {
        Binding(
            get: { value },
            set: { next in
                value = next
                guard isTouchEditing else { return }
                onPreview(title, format(next))
            }
        )
    }

    private func touchEditingChanged(_ editing: Bool) {
        isTouchEditing = editing
        onPreview(title, format(value))
    }
}

private enum LayoutPage: String, CaseIterable, Identifiable {
    case cards = "Card Layout", cover = "Cover Appearance", text = "Text Size"
    case tabs = "Bottom Navigation Tab Bar", visibility = "Visible Details", screen = "Screen Options"

    var id: String { rawValue }
    var icon: String {
        switch self {
        case .cards: "rectangle.grid.2x2"
        case .cover: "photo"
        case .text: "textformat.size"
        case .tabs: "rectangle.bottomthird.inset.filled"
        case .visibility: "eye"
        case .screen: "display"
        }
    }
}

private extension LibraryLayoutMetric {
    var explanation: String {
        switch id {
        case "library.options.card-size": "Scale the entire card and its contents."
        case "library.options.card-width": "Stretch the card horizontally."
        case "library.options.card-height": "Adjust the height without changing the width."
        case "library.options.vertical-position": "Move the library up or down."
        case "library.options.spacing": "Set the gap between neighboring cards."
        case "library.options.glass-padding": "Space beside the cover and text."
        case "library.options.glass-padding-height": "Space above and below the card contents."
        case "library.options.content-spacing": "Space between the image, title and details."
        case "library.options.card-corners": "Round the outer glass edges."
        case "library.options.cover-corners": "Round just the cover artwork."
        case "library.options.cover-shadow": "Adjust the depth of the shadow behind the image."
        case "library.options.cover-opacity": "Fade the artwork without fading the title."
        case "library.options.game-name-size": "Scale game titles."
        case "library.options.game-info-size": "Scale file details and region text."
        case "library.options.tab-bar-height": "Adjust the height of the navigation bar."
        case "library.options.tab-bar-icon-size": "Scale the navigation symbols."
        case "library.options.tab-bar-label-size": "Scale the text beside or below the icons."
        case "library.options.tab-bar-clearance": "Move the tab bar relative to the bottom edge."
        default: title
        }
    }
}

struct LiveLibraryPanel<Move: Gesture, Resize: Gesture>: View {
    let controller: GameLibraryControllerCoordinator
    let landscape: Bool
    let logoAvailable: Bool
    let drag: Move
    let resize: Resize
    @State private var page: LayoutPage?
    @Environment(\.uiAccentColour) private var accent
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    private var appearance: GameLibraryAppearance { controller.appearance }
    private var settings: SettingsStore { controller.settings }
    private var tabBar: MenuTabBarAppearance { .shared }
    private var history: LibraryLayoutHistory { controller.layoutHistory }
    private var editor: LibraryEditSession { controller.editor }

    var body: some View {
        VStack(spacing: 0) {
            header
            if editor.showsLayoutTools {
                Divider()
                ScrollView {
                    VStack(spacing: 8) {
                        if let page { detail(page) } else { categories }
                    }
                    .padding(10)
                }
                .scrollBounceBehavior(.basedOnSize)
                .id(page)
                .frame(maxHeight: .infinity)
                Divider()
                actions
            }
        }
        .font(.subheadline)
        .buttonStyle(.plain)
        .tint(accent)
        .frame(maxWidth: .infinity, maxHeight: .infinity)
        .glassSurface(clear: false, cornerRadius: 24)
        .shadow(color: .black.opacity(0.18), radius: 12, y: 4)
        .accessibilityAction(.escape) {
            if page != nil { page = nil } else { controller.setArranging(false, cancel: true) }
        }
    }

    private var header: some View {
        HStack(spacing: 0) {
            if editor.showsLayoutTools {
                Image(systemName: "arrow.up.left.and.arrow.down.right")
                    .frame(width: 40, height: 42).contentShape(Rectangle())
                    .gesture(resize)
                    .accessibilityLabel("Drag to resize the editor")
                if page != nil {
                    Button { navigate(nil) } label: {
                        Image(systemName: "chevron.backward").frame(width: 36, height: 42)
                    }.accessibilityLabel("Back")
                }
            }
            HStack(spacing: 6) {
                Image(systemName: "arrow.up.and.down.and.arrow.left.and.right").foregroundStyle(.secondary)
                Text(settings.localized(page?.rawValue ?? "Library Layout"))
                    .fontWeight(.semibold).lineLimit(1).minimumScaleFactor(0.7)
            }
            .frame(maxWidth: .infinity, minHeight: 42)
            .contentShape(Rectangle())
            .gesture(drag)
            .accessibilityHint("Drag to move the editor")
            Button {
                withAnimation(reduceMotion ? nil : .snappy) { editor.showsLayoutTools.toggle() }
            } label: {
                Image(systemName: editor.showsLayoutTools ? "chevron.down.circle" : "chevron.up.circle")
                    .font(.title3).frame(width: 42, height: 42)
            }
            .accessibilityLabel(editor.showsLayoutTools ? "Collapse" : "Expand")
        }
        .padding(.horizontal, 5)
    }

    private var actions: some View {
        HStack(spacing: 3) {
            Button("Cancel") { controller.setArranging(false, cancel: true) }
                .frame(minHeight: 42)
            Spacer(minLength: 0)
            Button { editor.addFolder() } label: {
                Image(systemName: "folder.badge.plus").frame(width: 38, height: 42)
            }
            .disabled(!controller.library.arrangement.hasUngroupedGames)
            .accessibilityLabel("Add Folder")
            Button(action: history.undo) {
                Image(systemName: "arrow.uturn.backward").frame(width: 38, height: 42)
            }
            .buttonRepeatBehavior(.enabled).disabled(!history.canUndo).accessibilityLabel("Undo")
            Button(action: history.redo) {
                Image(systemName: "arrow.uturn.forward").frame(width: 38, height: 42)
            }
            .buttonRepeatBehavior(.enabled).disabled(!history.canRedo).accessibilityLabel("Redo")
            Spacer(minLength: 0)
            Button { controller.setArranging(false) } label: {
                Text("Apply").fontWeight(.semibold).padding(.horizontal, 12).frame(height: 34)
                    .background(accent.opacity(0.26), in: .capsule)
            }
        }
        .lineLimit(1).minimumScaleFactor(0.75)
        .padding(.horizontal, 14).padding(.vertical, 3)
    }

    private func navigate(_ next: LayoutPage?) {
        withAnimation(reduceMotion ? nil : .easeInOut(duration: 0.16)) { page = next }
    }

    private var categories: some View {
        Group {
            HStack {
                Text(landscape ? "Landscape" : "Portrait").font(.caption.bold()).foregroundStyle(.secondary)
                Spacer()
                Picker("View", selection: Binding(get: { appearance.libraryLayout }, set: {
                    appearance.libraryLayout = $0
                    history.record()
                })) {
                    Text("Grid").tag("grid")
                    Text("List").tag("list")
                }.pickerStyle(.segmented).frame(maxWidth: 155)
            }
            ForEach(LayoutPage.allCases) { item in
                Button { navigate(item) } label: {
                    HStack(spacing: 10) {
                        Image(systemName: item.icon).frame(width: 24)
                        Text(settings.localized(item.rawValue)).multilineTextAlignment(.leading)
                        Spacer()
                        Image(systemName: "chevron.forward").font(.caption.bold()).foregroundStyle(.secondary)
                    }
                    .frame(minHeight: 42).padding(.horizontal, 12).contentShape(Rectangle())
                }
                .layoutEditorRow()
            }
            Button {
                appearance.resetActiveGameLibraryViewOptions(isLandscape: landscape)
                history.record()
            } label: {
                Label("Reset This Orientation", systemImage: "arrow.counterclockwise")
                    .frame(maxWidth: .infinity, minHeight: 44)
            }
            .layoutEditorRow()
        }
    }

    @ViewBuilder private func detail(_ page: LayoutPage) -> some View {
        switch page {
        case .visibility:
            option("Game Name", "Show the game title on each card.", appearance.activeHideGameNameBinding(isLandscape: landscape), invert: true)
            option("Game Info", "Show file type and size.", appearance.activeHideGameInfoBinding(isLandscape: landscape), invert: true)
            option("Favorite Star", "Show the shortcut for marking favorites.", appearance.activeHideFavoriteButtonBinding(isLandscape: landscape), invert: true)
            option("Region Flag", "Show the disc region with the file details.", appearance.activeHideRegionFlagBinding(isLandscape: landscape), invert: true)
            option("Running Indicator", "Mark the game currently running.", appearance.activeHideRunningIndicatorBinding(isLandscape: landscape), invert: true)
            option("Single-Line Names", "Truncate long titles instead of wrapping.", appearance.activeSingleLineGameNamesBinding(isLandscape: landscape))
        case .screen:
            let logo = appearance.activeUseGamesLogoBinding(isLandscape: landscape)
            option("Games Title", "Show the heading above the library.", appearance.activeHideGamesScreenTitleBinding(isLandscape: landscape), invert: true)
                .disabled(logoAvailable && logo.wrappedValue)
            option("Games Logo", "Replace the title with your custom logo.", logoAvailable ? logo : .constant(false))
                .disabled(!logoAvailable)
            option("Landscape Cover Flow", "Scroll covers horizontally in landscape grid view.", Bindable(appearance).landscapeCoverFlowEnabled)
            option("Game Add-ons", "List individual downloads in the game context menu.", Bindable(settings.appearance).showGameAddOnsInContextMenu)
        default:
            if page == .tabs {
                option("Tab Labels", "Show the name of each navigation tab.", tabBar.activeBottomNavigationTabBarShowsLabelsBinding(isLandscape: landscape))
            }
            let groups = LibraryLayoutMetric.groups(appearance: appearance, tabBar: tabBar, landscape: landscape)
            if let group = groups.first(where: { $0.title == page.rawValue }) {
                ForEach(group.metrics) { metric in
                    LayoutAdjustment(metric: metric, record: history.record)
                }
            }
        }
    }

    private func option(_ title: String, _ explanation: String, _ value: Binding<Bool>, invert: Bool = false) -> some View {
        Toggle(isOn: Binding(get: { value.wrappedValue != invert }, set: {
            value.wrappedValue = $0 != invert
            history.record()
        })) {
            VStack(alignment: .leading, spacing: 3) {
                Text(settings.localized(title)).fontWeight(.medium)
                Text(explanation).font(.caption).foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
            }
        }
        .toggleStyle(.switch)
        .padding(12)
        .layoutEditorRow()
    }
}

private extension View {
    func layoutEditorRow() -> some View {
        background(Color.primary.opacity(0.07), in: .rect(cornerRadius: 14))
    }
}

private struct LayoutAdjustment: View {
    let metric: LibraryLayoutMetric
    let record: () -> Void

    var body: some View {
        VStack(alignment: .leading, spacing: 4) {
            HStack {
                Text(metric.title).fontWeight(.semibold)
                Spacer(minLength: 4)
                Text(metric.format(metric.value.wrappedValue))
                    .monospacedDigit().fontWeight(.medium).fixedSize()
            }
            Text(metric.explanation).font(.caption).foregroundStyle(.secondary)
            HStack(spacing: 4) {
                stepper(-1)
                Slider(value: metric.value, in: metric.range, step: metric.step) { editing in
                    if !editing { record() }
                }
                .accessibilityLabel(metric.title)
                .accessibilityValue(metric.format(metric.value.wrappedValue))
                stepper(1)
            }
        }
        .padding(.horizontal, 12).padding(.top, 10).padding(.bottom, 4)
        .layoutEditorRow()
    }

    private func stepper(_ direction: Double) -> some View {
        Button {
            let value = metric.value.wrappedValue + direction * metric.step
            metric.value.wrappedValue = min(metric.range.upperBound, max(metric.range.lowerBound, (value * 100).rounded() / 100))
            record()
        } label: {
            Image(systemName: direction < 0 ? "minus.circle" : "plus.circle")
                .font(.title3).frame(width: 36, height: 42)
        }
        .disabled(direction < 0 ? metric.value.wrappedValue <= metric.range.lowerBound
                                : metric.value.wrappedValue >= metric.range.upperBound)
        .buttonRepeatBehavior(.enabled)
        .accessibilityLabel((direction < 0 ? "Decrease " : "Increase ") + metric.title)
    }
}

#Preview("Card size adjustment") {
    @Previewable @State var scale = 1.0
    LayoutAdjustment(metric: LibraryLayoutMetric(id: "library.options.card-size", title: "Card Size",
                                               value: $scale, range: 0.72...1.32, step: 0.01, points: false),
                     record: {})
        .padding().glassSurface(clear: false, cornerRadius: 24).padding()
}
