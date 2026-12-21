// GameplayLaunchOverlay.swift — launch card that zooms into the game
// SPDX-License-Identifier: GPL-3.0+

import SwiftUI

/// Rebuilds the selected card as a live SwiftUI Liquid Glass surface while the
/// menu tree is dismantled underneath it. The cover and text scale with the
/// glass geometry, then the complete surface fades into the live Metal view.
struct GameplayLaunchOverlay: View {
    let transition: GameplayLaunchTransition
    let onBeginAudioFade: (TimeInterval) -> Void
    let onRevealGameplay: () -> Void
    let onComplete: () -> Void

    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    @State private var zoomed = false
    @State private var fadingOut = false
    @State private var skip = false
    private var options: GameInfoOptions { SettingsStore.shared.appearance.gameInfoOptions }

    var body: some View {
        GeometryReader { geometry in
            let viewport = geometry.frame(in: .global)
            let sourceCenter = CGPoint(
                x: transition.sourceFrame.midX - viewport.minX,
                y: transition.sourceFrame.midY - viewport.minY
            )
            let size = geometry.size
            let info = transition.onlineGame != nil
            let side = info && size.width > size.height
            let width = min(610, size.width * (side ? 0.49 : 0.91))
            let height = min(360, size.height * (side ? 0.82 : 0.42))
            let gap: CGFloat = 18
            let cardArea = !info ? size : CGSize(
                width: side ? size.width * 0.86 - width - gap : size.width,
                height: side ? size.height : size.height * 0.86 - height - gap
            )
            let destinationCenter = CGPoint(
                x: (size.width - (side ? width + gap : 0)) / 2,
                y: (size.height - (info && !side ? height + gap : 0)) / 2 + (info && !side ? size.height * 0.02 : 0)
            )
            let destinationScale = zoomScale(in: cardArea)
            let artworkHeight = min(cardArea.height * 0.94, cardArea.width * 1.30, 590)
            let artworkSize = CGSize(width: artworkHeight * 0.69, height: artworkHeight)
            let expanded = zoomed || (reduceMotion && info)

            ZStack {
                Color.black
                    .opacity(zoomed && !reduceMotion ? 0.14 : 0)

                Group {
                    if info {
                        let frame = expanded ? artworkSize : transition.sourceFrame.size
                        LaunchArtwork(transition: transition)
                            .frame(width: frame.width, height: frame.height)
                    } else {
                        FluidGameplayLaunchCard(transition: transition)
                            .frame(width: transition.sourceFrame.width, height: transition.sourceFrame.height)
                            .scaleEffect(expanded ? destinationScale : 1)
                    }
                }
                    .position(expanded ? destinationCenter : sourceCenter)
                    .shadow(
                        color: .black.opacity(fadingOut ? 0 : 0.34),
                        radius: zoomed ? 26 : 8,
                        y: zoomed ? 14 : 4
                    )

                if let game = transition.onlineGame {
                    LaunchInfoPanel(game: game, options: options, compact: height < 280)
                        .frame(width: width, height: height)
                        .position(x: side ? size.width * 0.93 - width / 2 : size.width / 2,
                                  y: side ? size.height / 2 : size.height * 0.95 - height / 2)
                        .opacity(expanded ? 1 : 0)
                }
            }
            .stableMenuContentGlassContainer()
            .opacity(fadingOut ? 0 : 1)
        }
        .contentShape(Rectangle())
        .onTapGesture { if !fadingOut { skip = true } }
        .ignoresSafeArea()
        .allowsHitTesting(transition.onlineGame != nil && !fadingOut)
        .accessibilityHidden(transition.onlineGame == nil)
        .accessibilityAction { if !fadingOut { skip = true } }
        .accessibilityAction(.escape) { if !fadingOut { skip = true } }
        .onAppear {
            guard !reduceMotion else { return }
            DispatchQueue.main.async {
                withAnimation(.spring(response: 0.42, dampingFraction: 0.86)) {
                    zoomed = true
                }
            }
        }
        .id(transition.id)
        .task(id: skip) {
            await revealWhenEmulationIsRunning()
        }
    }

    private func zoomScale(in viewport: CGSize) -> CGFloat {
        guard transition.sourceFrame.width > 0, transition.sourceFrame.height > 0 else {
            return 1.2
        }

        let availableWidthScale = (viewport.width * 0.72) / transition.sourceFrame.width
        let availableHeightScale = (viewport.height * 0.76) / transition.sourceFrame.height
        return min(2.1, max(1.16, min(availableWidthScale, availableHeightScale)))
    }

    @MainActor
    private func revealWhenEmulationIsRunning() async {
        // Network tasks never gate gameplay. Count reading time after the zoom settles.
        if !skip {
            let delay = transition.onlineGame != nil
                ? options.duration + (reduceMotion ? 0 : 0.42)
                : (reduceMotion ? 0.24 : 1.42)
            do { try await Task.sleep(for: .seconds(delay)) } catch { return }
            if transition.onlineGame == nil {
                for _ in 0..<24 where !ARMSX2Bridge.isVMRunning() {
                    do { try await Task.sleep(for: .milliseconds(50)) } catch { return }
                }
            }
        }
        guard !Task.isCancelled, !fadingOut else { return }
        let fadeDuration = skip ? 0.10 : (reduceMotion ? 0.15 : 0.30)
        onBeginAudioFade(fadeDuration)
        withAnimation(.easeOut(duration: fadeDuration)) {
            onRevealGameplay()
            fadingOut = true
        }

        try? await Task.sleep(nanoseconds: UInt64(fadeDuration * 1_000_000_000))
        guard !Task.isCancelled else { return }
        onComplete()
    }
}

/// Size the artwork and its glass together. The library may be a shallow
/// list row, so its aspect ratio is not suitable for the expanded cover.
private struct LaunchArtwork: View {
    let transition: GameplayLaunchTransition

    var body: some View {
        Color.clear
            .overlay {
                if let image = transition.coverImage {
                    Image(uiImage: image)
                        .resizable().scaledToFill()
                } else {
                    Image(systemName: "opticaldisc").font(.system(size: 64, weight: .light))
                }
            }
            .clipShape(.rect(cornerRadius: 18))
            .padding(10)
            .glassSurface(clear: true, cornerRadius: 28)
    }
}

private struct LaunchGameFacts: Sendable {
    let title: String?
    let details: String
    let format: String?
    let summary: String

    static func fetch(_ serial: String) async -> Self? {
        // OPL indexes discs by product code. Never include local paths or filenames.
        let id = serial.uppercased().filter { $0.isLetter || $0.isNumber }
        guard id.range(of: "^[A-Z]{4}[0-9]{5}$", options: .regularExpression) != nil else { return nil }
        let key = "\(id.prefix(4))_\(id.dropFirst(4).prefix(3)).\(id.suffix(2))"
        guard let url = URL(string: "https://raw.githubusercontent.com/Tom-Bruise/PS2-OPL-CFG-Database/master/CFG_en/\(key).cfg"),
              let (data, response) = try? await URLSession.shared.data(for: URLRequest(url: url, timeoutInterval: 3.5)),
              (response as? HTTPURLResponse)?.statusCode == 200, data.count < 32768,
              let text = String(data: data, encoding: .utf8) else { return nil }
        var fields: [String: String] = [:]
        for line in text.split(whereSeparator: \.isNewline) {
            let pair = line.split(separator: "=", maxSplits: 1)
            if pair.count == 2 { fields[String(pair[0])] = pair[1].trimmingCharacters(in: .whitespaces) }
        }
        let release = fields["Release"] ?? ""
        let year = release.range(of: "(19|20)[0-9]{2}", options: .regularExpression).map { String(release[$0]) }
        let players = fields["PlayersText"].flatMap(Int.init).map { $0 == 1 ? "1 player" : "\($0) players" }
        let details = [year, fields["Developer"], fields["Genre"], players].compactMap { $0 }.filter { !$0.isEmpty }
        return Self(title: fields["Title"], details: details.joined(separator: " · "),
                    format: fields["VmodeText"], summary: fields["Description"] ?? "")
    }
}

private struct LaunchInfoPanel: View {
    let game: ISOEntry
    let options: GameInfoOptions
    let compact: Bool
    @State private var facts: LaunchGameFacts?
    @State private var downloads = GameAddOnCatalog()

    var body: some View {
        let disc = CatalogDisc(game)
        let counts = GameDownloadCounts(game: game, addOns: downloads)
        let details = facts?.details ?? ""
        let summary = facts?.summary ?? ""
        VStack(alignment: .leading, spacing: compact ? 6 : 10) {
            Text(facts?.title.flatMap { $0.isEmpty ? nil : $0 } ?? game.displayName)
                .font(compact ? .title3.bold() : .title2.bold())
                .lineLimit(2).minimumScaleFactor(0.7).layoutPriority(2)
            Text(details.isEmpty ? "PlayStation 2" : details)
                .font(.subheadline.weight(.medium)).lineLimit(2).minimumScaleFactor(0.8)
            if options.discDetails {
                Text([game.regionFlag, disc.serial, facts?.format, game.name.pathExtensionLabel, game.sizeLabel]
                    .compactMap { $0 }.filter { !$0.isEmpty }.joined(separator: " · "))
                    .font(.caption.monospacedDigit()).lineLimit(1).minimumScaleFactor(0.7)
                    .foregroundStyle(.white.opacity(0.8))
            }
            if options.description && !summary.isEmpty {
                Text(summary)
                    .font(compact ? .caption : .subheadline)
                    .lineLimit(compact ? 4 : 6).layoutPriority(-1)
            }
            if options.downloads {
                HStack(spacing: 10) {
                    Label("\(counts.saves) Saves", systemImage: "memorychip")
                    Label("\(counts.textures) HD", systemImage: "photo")
                    Label("\(counts.codes) Cheats & Patches", systemImage: "wrench.and.screwdriver")
                }
                .font(.caption.bold()).lineLimit(1).minimumScaleFactor(0.65)
            }
            Divider().overlay(.white.opacity(0.25))
            Label("Tap anywhere to play", systemImage: "hand.tap")
                .font(.footnote.weight(.semibold)).frame(maxWidth: .infinity)
                .accessibilityAddTraits(.isButton)
        }
        .foregroundStyle(.white)
        .shadow(color: .black.opacity(0.55), radius: 2, y: 1)
        .padding(compact ? 14 : 20)
        .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .leading)
        .glassSurface(tint: .black.opacity(options.panelTint), clear: true, forceClear: true, cornerRadius: 26)
        .task(id: disc) { facts = await LaunchGameFacts.fetch(disc.serial) }
        .task(id: disc) {
            if options.downloads { await downloads.checkSaves(for: counts.serial) }
        }
        .task(id: disc) {
            if options.downloads {
                await downloads.scan(.init(discs: [disc: game.metadata[.title] ?? ""], retry: downloads.retry))
            }
        }
    }
}

struct FluidGameplayLaunchCard: View {
    let transition: GameplayLaunchTransition
    var showsUnselectedFavoriteIndicator = false

    var body: some View {
        Group {
            switch transition.style {
            case .list:
                listContent
            case .grid, .coverFlow:
                coverContent
            }
        }
        .frame(maxWidth: .infinity, maxHeight: .infinity)
        .overlay(alignment: .topTrailing) {
            if transition.showsFavoriteIndicator,
               transition.isFavorite || showsUnselectedFavoriteIndicator {
                Image(systemName: transition.isFavorite ? "star.fill" : "star")
                    .font(.callout.weight(.semibold))
                    .foregroundStyle(
                        transition.isFavorite ? .yellow : .white.opacity(0.86)
                    )
                    .padding(10)
                    .shadow(color: .black.opacity(0.28), radius: 4, y: 2)
            }
        }
        .glassSurface(
            interactive: true,
            clear: transition.usesClearGlass,
            cornerRadius: transition.cornerRadius
        )
        .clipShape(
            RoundedRectangle(
                cornerRadius: transition.cornerRadius,
                style: .continuous
            )
        )
    }

    private var listContent: some View {
        HStack(spacing: 12) {
            cover

            VStack(alignment: .leading, spacing: 4) {
                if transition.showsGameName {
                    Text(transition.title)
                        .font(.body.weight(.medium))
                        .foregroundStyle(.primary)
                        .lineLimit(transition.usesSingleLineGameName ? 1 : 2)
                }
                if transition.showsGameInfo {
                    Text(transition.detail)
                        .font(.caption)
                        .foregroundStyle(.secondary)
                        .lineLimit(1)
                }
            }
            .frame(maxWidth: .infinity, alignment: .leading)

            Image(systemName: "chevron.right")
                .font(.caption)
                .foregroundStyle(.secondary)
        }
        .padding(12)
    }

    private var coverContent: some View {
        VStack(spacing: transition.style == .coverFlow ? 8 : 10) {
            cover
                .shadow(color: .black.opacity(0.28), radius: 18, y: 10)

            if transition.showsGameName || transition.showsGameInfo {
                VStack(spacing: 4) {
                    if transition.showsGameName {
                        Text(transition.title)
                            .font(.subheadline.weight(.semibold))
                            .foregroundStyle(.primary)
                            .multilineTextAlignment(.center)
                            .lineLimit(
                                transition.usesSingleLineGameName ? 1 : 2
                            )
                    }
                    if transition.showsGameInfo {
                        Text(transition.detail)
                            .font(.caption2)
                            .foregroundStyle(.secondary)
                            .lineLimit(1)
                    }
                }
                .frame(maxWidth: .infinity)
            }
        }
        .padding(transition.style == .coverFlow ? 8 : 12)
    }

    private var cover: some View {
        ZStack {
            RoundedRectangle(cornerRadius: 10, style: .continuous)
                .fill(Color(.secondarySystemGroupedBackground))

            if let image = transition.coverImage {
                Image(uiImage: image)
                    .resizable()
                    .scaledToFill()
            } else {
                VStack(spacing: 6) {
                    Image(
                        systemName: transition.gameName.lowercased().hasSuffix(".chd")
                            ? "archivebox"
                            : "opticaldisc"
                    )
                    .font(.system(size: 24, weight: .medium))
                    Text(
                        transition.gameName.lowercased().hasSuffix(".chd")
                            ? "CHD"
                            : "PS2"
                    )
                    .font(.caption2.bold())
                }
                .foregroundStyle(.secondary)
            }
        }
        .frame(
            width: transition.coverSize.width,
            height: transition.coverSize.height
        )
        .clipShape(RoundedRectangle(cornerRadius: 10, style: .continuous))
    }
}
