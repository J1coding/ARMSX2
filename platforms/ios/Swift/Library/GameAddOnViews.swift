// SPDX-License-Identifier: GPL-3.0+

import SwiftUI
import UniformTypeIdentifiers

@MainActor @Observable
final class GameCatalogIndex {
    let addOns = GameAddOnCatalog()
    var games: [ISOEntry] { GameLibraryModel.shared.games }
    var scanKey: GameAddOnCatalog.ScanKey {
        var discs: [CatalogDisc: String] = [:]
        for game in games {
            discs[CatalogDisc(game)] = game.metadata[.title] ?? ""
        }
        return .init(discs: discs, retry: addOns.retry)
    }

}

struct GameCatalogScan: View {
    let library: GameCatalogIndex

    var body: some View {
        let key = library.scanKey
        Color.clear
            .allowsHitTesting(false)
            .task(id: key, priority: .utility) {
                await library.addOns.scan(key)
            }
    }
}

struct GameAddOnCover: View {
    let game: ISOEntry
    let width: CGFloat
    @Environment(\.uiAccentColour) private var accent

    var body: some View {
        CoverThumbnailView(gameName: game.name, coverURL: game.coverURL, coverSignature: game.coverSignature,
                           width: width, height: width * 1.42, placeholderTint: accent)
            .overlay { RoundedRectangle(cornerRadius: 10).strokeBorder(.white.opacity(0.18)) }
            .accessibilityHidden(true)
    }
}

struct GameDownloadCounts {
    let codes: String
    let textures: String
    let saves: String
    let serial: String

    @MainActor init(game: ISOEntry, addOns: GameAddOnCatalog) {
        let disc = CatalogDisc(game)
        let found = addOns.results[disc]
        let count = found.map { $0.stale && $0.count == 0 ? "–" : $0.count.formatted() }
        let packs = addOns.packs[disc.textureSerial ?? ""]?.count ?? 0
        textures = disc.textureSerial == nil ? "–" : addOns.catalogReady ? packs.formatted() : (addOns.scanning ? "…" : "–")
        codes = disc.crc.isEmpty ? "–" : count ?? "…"
        serial = PS2SaveCatalog.serial(disc.serial)
        saves = serial.isEmpty ? "–" : addOns.saveCounts[serial] ?? "…"
    }
}

struct GameDownloadBadge: View {
    let game: ISOEntry
    let addOns: GameAddOnCatalog

    var body: some View {
        let counts = GameDownloadCounts(game: game, addOns: addOns)
        GameDownloadPill(saves: counts.saves, textures: counts.textures, codes: counts.codes)
            .accessibilityElement(children: .ignore)
            .accessibilityLabel("\(counts.saves) saves, \(counts.textures) texture packs, \(counts.codes) cheats and patches")
            .task(id: "\(counts.serial).\(addOns.retry)", priority: .utility) { await addOns.checkSaves(for: counts.serial) }
    }
}

private struct GameDownloadPill: View {
    let saves: String
    let textures: String
    let codes: String
    @Environment(\.accessibilityReduceTransparency) private var reduceTransparency

    var body: some View {
        let counts = HStack(spacing: 4) {
            count(saves, icon: "memorychip")
            count(textures, icon: "photo.stack.fill")
            count(codes, icon: "bolt.fill")
        }
        .font(.system(size: 10, weight: .bold).monospacedDigit())
        .lineLimit(1)
        .minimumScaleFactor(0.65)
        .foregroundStyle(.white)
        .shadow(color: .black.opacity(0.8), radius: 1.5, y: 1)
        .padding(.horizontal, 5)
        .padding(.vertical, 3)

        if reduceTransparency {
            counts.background(.black.opacity(0.9), in: .capsule)
        } else if #available(iOS 26.0, *) {
            // Keep the badge's backdrop separate from surrounding card glass.
            GlassEffectContainer {
                counts.glassEffect(.clear.tint(.black.opacity(0.24)), in: .capsule)
            }
        } else {
            counts.background(.black.opacity(0.42), in: .capsule)
                .background(.ultraThinMaterial, in: .capsule)
                .overlay { Capsule().strokeBorder(.white.opacity(0.25), lineWidth: 0.75) }
        }
    }

    private func count(_ value: String, icon: String) -> some View {
        HStack(spacing: 1.5) {
            Image(systemName: icon)
                .imageScale(.small)
                .accessibilityHidden(true)
            Text(verbatim: value)
        }
    }
}

#Preview("Game download counts") {
    HStack(spacing: 16) {
        GameDownloadPill(saves: "8", textures: "2", codes: "124")
        GameDownloadPill(saves: "…", textures: "–", codes: "0")
    }
    .padding(24)
    .background(LinearGradient(colors: [.indigo, .orange], startPoint: .leading, endPoint: .trailing))
}

struct GameAddOnSummary: View {
    let game: ISOEntry
    let addOns: GameAddOnCatalog
    let dismiss: () -> Void
    @State private var showingDetail = false
    @State private var isBusy = false
    @Environment(\.uiAccentColour) private var accent
    @Environment(\.menuControllerInputRouter) private var input

    private var disc: CatalogDisc { CatalogDisc(game) }

    var body: some View {
        GeometryReader { proxy in
            let compact = proxy.size.height < 500
            ZStack {
                Color.black.opacity(0.38)
                    .ignoresSafeArea()
                    .onTapGesture(perform: close)
                    .accessibilityHidden(true)
                OverlayPanelScaffold(usesRegularGlass: true) {
                    VStack(spacing: 12) {
                        header(compact: compact)
                        Divider()
                        ScrollView {
                            GameAddOnSections(game: game, addOns: addOns,
                                              onDetailChanged: { showingDetail = $0 },
                                              onBusyChanged: { isBusy = $0 })
                                .frame(maxWidth: .infinity, alignment: .leading)

                        }
                        .scrollBounceBehavior(.basedOnSize)
                        .frame(maxHeight: min(670, max(110, proxy.size.height - (compact ? 136 : 212))))
                    }
                    .padding(compact ? 14 : 20)
                    .frame(maxWidth: 540)
                    .contentShape(.rect)
                }
                .padding(.horizontal, 18)
                .padding(.vertical, 12)
            }
            .frame(maxWidth: .infinity, maxHeight: .infinity)
        }
        .accessibilityElement(children: .contain)
        .accessibilityAddTraits(.isModal)
        .accessibilityAction(.escape) { close() }
        .controllerAccessibilityNavigation(controllerInput: input, isActive: !showingDetail,
                                           scopeKey: "addons.summary", priority: 610,
                                           onBack: { close(); return true })
    }

    private var highlight: Color { blendPaletteEffectColor(accent, .white, amount: 0.55) }

    private func header(compact: Bool) -> some View {
        HStack(spacing: 12) {
            GameAddOnCover(game: game, width: compact ? 34 : 48)
            VStack(alignment: .leading, spacing: 3) {
                Text("Game Add-ons").font(.caption.bold()).foregroundStyle(highlight)
                Text(verbatim: game.displayName).font(.headline).lineLimit(2)
                let identity = [disc.serial, disc.crc].filter { !$0.isEmpty }.joined(separator: " · ")
                if !identity.isEmpty {
                    Text(verbatim: identity).font(.caption.monospacedDigit()).foregroundStyle(.secondary)
                }
            }
            .accessibilityAddTraits(.isHeader)
            Spacer(minLength: 0)
            Button(action: close) {
                Image(systemName: "xmark").font(.subheadline.bold())
                    .frame(width: 44, height: 44).background(.white.opacity(0.12), in: .circle)
            }
            .buttonStyle(LibraryPressStyle())
            .accessibilityLabel("Close")
            .disabled(isBusy)
            .controllerAccessibilityActionTarget(id: "addons.summary.done", label: "Close", action: close)
        }
        .layoutPriority(1)
    }

    private func close() {
        if !isBusy { dismiss() }
    }
}

struct GameAddOnSections: View {
    enum Detail: Identifiable {
        case manager
        case saves
        case texture(TextureCatalogPack)

        var id: String {
            switch self {
            case .manager: "manager"
            case .saves: "saves"
            case .texture(let pack): "pack.\(pack.id)"
            }
        }
    }

    let game: ISOEntry
    @State private var addOns: GameAddOnCatalog
    @State private var model: TextureCatalogModel
    @State private var detail: Detail?
    @State private var installationError: String?
    private let scansGame: Bool
    private let downloadsInline: Bool
    @State private var textureRequestID: String?
    var onDetailChanged: (Bool) -> Void
    var onBusyChanged: (Bool) -> Void
    @Environment(\.uiAccentColour) private var accent
    @State private var installedIDs = Set<String>()
    @State private var active: String?
    @State private var saving = false
    @State private var work: Task<Void, Never>?
    @State private var failedID: String?
    @Environment(\.menuControllerInputRouter) private var input

    init(game: ISOEntry, addOns: GameAddOnCatalog? = nil, downloadsInline: Bool = false,
         onDetailChanged: @escaping (Bool) -> Void = { _ in },
         onBusyChanged: @escaping (Bool) -> Void = { _ in }) {
        self.game = game
        self.scansGame = addOns == nil
        self.downloadsInline = downloadsInline
        self.onDetailChanged = onDetailChanged
        self.onBusyChanged = onBusyChanged
        _addOns = State(initialValue: addOns ?? GameAddOnCatalog())
        _model = State(initialValue: TextureCatalogModel(serial: game.metadata[.serial] ?? ""))
    }

    private var disc: CatalogDisc { CatalogDisc(game) }
    private var matches: CatalogPatchMatches? { addOns.results[disc] }
    private var packs: [TextureCatalogPack] { addOns.packs[disc.textureSerial ?? ""] ?? [] }

    var body: some View {
        contents
            .task { await model.refreshInstalled() }
            .task(id: addOns.retry, priority: .utility) {
                if scansGame {
                    await addOns.scan(.init(discs: [disc: game.metadata[.title] ?? ""], retry: addOns.retry))
                }
            }
            .onChange(of: detail != nil) { _, shown in onDetailChanged(shown) }
            .onChange(of: model.active != nil || active != nil || saving, initial: true) { _, busy in onBusyChanged(busy) }
            .onDisappear { work?.cancel() }
            .sheet(item: $detail) { item in
                switch item {
                case .saves:
                    PS2SavesView(game: game, controllerInput: input)
                case .manager:
                    CheatsPatchesManagerView(isoName: game.bootName, gameTitle: game.displayName,
                                             launchContext: .library, controllerInput: input)
                case .texture(let pack):
                    TexturePackPage(pack: pack, model: model, controllerInput: input)
                }
            }
    }

    private var highlight: Color { blendPaletteEffectColor(accent, .white, amount: 0.55) }

    private var contents: some View {
        VStack(alignment: .leading, spacing: 8) {
            GameSaveRows(serial: PS2SaveCatalog.serial(disc.serial), highlight: highlight, addOns: addOns,
                         onBusyChanged: { saving = $0 }, showsManager: !downloadsInline) { detail = .saves }
            Divider().padding(.vertical, 3)
            AddOnHeading(title: "Online HD Textures", count: packs.count, tint: highlight)
            textureRows
            Divider().padding(.vertical, 3)
            entries("Online Patches", matches?.patches ?? [], isCheat: false)
            Divider().padding(.vertical, 3)
            entries("Online Cheats", matches?.cheats ?? [], isCheat: true)
            if addOns.incomplete {
                Text("Some sources are unavailable. Showing cached results.").font(.caption)
            }
            if scansGame && !addOns.scanning && (addOns.incomplete || !addOns.catalogReady) {
                Button("Retry Add-ons") { addOns.retry += 1 }
                    .font(.caption.weight(.semibold))
                    .controllerAccessibilityActionTarget(id: "addons.retry", label: "Retry Add-ons") { addOns.retry += 1 }
            }
            if !disc.crc.isEmpty {
                Text("Downloads stay off until enabled in Cheats & Patches.")
                    .font(.caption).foregroundStyle(.secondary)
            }
        }
        .font(.subheadline)
    }

    @ViewBuilder private var textureRows: some View {
        if disc.textureSerial == nil {
            Text("No matching disc serial.").font(.caption)
        } else if !addOns.catalogReady {
            if addOns.scanning { ProgressView("Checking texture packs…") }
            else { Text("The texture catalog is unavailable.").font(.caption) }
        } else if packs.isEmpty {
            Text("No matching texture packs.").font(.caption).foregroundStyle(.secondary)
        } else {
            LazyVStack(spacing: 8) {
                ForEach(packs) { pack in
                    textureRow(pack)
                }
            }
        }
    }

    private func textureRow(_ pack: TextureCatalogPack) -> some View {
        let installed = model.action(for: pack) == .installed
        let select = {
            if downloadsInline {
                guard model.active == nil, !installed else { return }
                textureRequestID = pack.id
                model.start(pack, reportsInline: true)
            } else {
                detail = .texture(pack)
            }
        }
        return Button(action: select) {
            HStack(spacing: 10) {
                if let preview = pack.preview {
                    AsyncImage(url: preview) { phase in
                        if let image = phase.image { image.resizable().scaledToFill() }
                        else { textureCover(pack) }
                    }.frame(width: 64, height: 48).clipShape(.rect(cornerRadius: 9))
                } else { textureCover(pack) }
                VStack(alignment: .leading, spacing: 2) {
                    Text(verbatim: pack.name).font(.subheadline.weight(.semibold)).lineLimit(2)
                    Text(verbatim: [pack.authors.joined(separator: ", "),
                        ByteCountFormatter.string(fromByteCount: pack.bytes, countStyle: .file)]
                        .joined(separator: " · ")).font(.caption).foregroundStyle(.secondary).lineLimit(2)
                    if model.active == pack.id {
                        if let progress = model.progress { ProgressView(progress).progressViewStyle(.linear) }
                        else { ProgressView("Installing…").font(.caption) }
                    } else if textureRequestID == pack.id, let error = model.installError {
                        Text(error).font(.caption).foregroundStyle(.orange)
                    }
                }
                Spacer(minLength: 4)
                if model.active == pack.id {
                    EmptyView()
                } else {
                    switch model.action(for: pack) {
                    case .download: Image(systemName: downloadsInline ? "arrow.down.circle" : "chevron.forward")
                    case .update: Text("Update").font(.caption.bold())
                    case .installed: Image(systemName: "checkmark.circle.fill")
                    }
                }
            }
            .padding(8)
            .background(.primary.opacity(0.07), in: .rect(cornerRadius: 14))
        }
        .buttonStyle(LibraryPressStyle())
        .disabled(downloadsInline && (model.active != nil || installed))
        .controllerAccessibilityActionTarget(id: "addons.pack.\(pack.id)", label: pack.name, action: select)
    }

    private func textureCover(_ pack: TextureCatalogPack) -> some View {
        TexturePackCover(title: pack.gameTitle, serial: disc.textureSerial ?? pack.lowestSerial,
                         width: 36, height: 50, cornerRadius: 7)
    }

    @ViewBuilder private func entries(_ title: LocalizedStringKey, _ items: [CatalogPatchFile.Entry], isCheat: Bool) -> some View {
        HStack {
            AddOnHeading(title: title, count: items.count, tint: highlight)
            if !isCheat && !downloadsInline {
                Button("Manage") { detail = .manager }
                    .font(.caption.bold()).foregroundStyle(highlight).frame(minHeight: 36)
                    .controllerAccessibilityActionTarget(id: "addons.manage", label: "Manage Cheats & Patches") { detail = .manager }
            }
        }
        if disc.crc.isEmpty {
            Text("Launch this game once to identify its version.").font(.caption)
        } else if matches == nil {
            ProgressView().controlSize(.small)
        } else if items.isEmpty {
            Text("No matches for this version.").font(.caption).foregroundStyle(.secondary)
        }
        LazyVStack(spacing: 8) {
        ForEach(items) { item in
            let installed = installedIDs.contains(item.id)
            GameDownloadRow(title: item.name, subtitle: item.summary.isEmpty ? item.file.source : item.summary,
                               symbol: item.symbol, tint: highlight, busy: active == item.id,
                               complete: installed, error: failedID == item.id ? installationError : nil) {
                download(item)
            }
            .disabled(active != nil || installed)
            .controllerAccessibilityActionTarget(id: "addons.download.\(item.id)",
                label: "Download \(item.name)") {
                    if !installed { download(item) }
                }
        }
        }
    }

    private func download(_ item: CatalogPatchFile.Entry) {
        guard active == nil else { return }
        active = item.id
        failedID = nil
        installationError = nil
        work = Task { @MainActor in
            defer { active = nil; work = nil }
            do {
                let text = try await item.loadSelection()
                try Task.checkCancellation()
                let store = PatchStore.shared
                guard !store.isDownloading else {
                    installationError = "Wait for the manager to finish and retry."
                    failedID = item.id
                    return
                }
                store.loadInstalled(forISO: game.bootName, launchContext: .library)
                guard store.currentCRC == disc.crc, store.currentSerial == disc.serial, store.canManageInstalledFiles else {
                    installationError = "Couldn’t confirm the game version. Refresh the library and try again."
                    failedID = item.id
                    return
                }
                let result = store.writePatch(text: text, forISO: game.bootName, asCheat: item.file.cheat,
                    autoEnable: false, source: .database, sourceDetail: item.file.source, stagingOnly: true)
                if result.isSuccess { installedIDs.insert(item.id) }
                else { installationError = result.message; failedID = item.id }
            } catch {
                if !Task.isCancelled {
                    installationError = "Preview expired. Refresh the add-ons and retry."
                    failedID = item.id
                }
            }
        }
    }
}

private struct AddOnHeading: View {
    let title: LocalizedStringKey
    let count: Int
    let tint: Color

    var body: some View {
        HStack(spacing: 7) {
            Text(title).font(.subheadline.bold())
            Text(count, format: .number).font(.caption.bold().monospacedDigit())
                .padding(.horizontal, 7).padding(.vertical, 2)
                .background(tint.opacity(0.14), in: .capsule)
            Spacer(minLength: 4)
        }
        .foregroundStyle(tint)
        .accessibilityAddTraits(.isHeader)
    }
}

private struct GameDownloadRow: View {
    let title: String
    let subtitle: String
    let symbol: String
    let tint: Color
    let busy: Bool
    let complete: Bool
    let error: String?
    var progress: Progress? = nil
    let download: () -> Void

    var body: some View {
        HStack(spacing: 10) {
            Image(systemName: symbol)
                .foregroundStyle(tint)
                .frame(width: 34, height: 34).background(tint.opacity(0.13), in: .rect(cornerRadius: 10))
                .accessibilityHidden(true)
            VStack(alignment: .leading, spacing: 2) {
                Text(verbatim: title).font(.subheadline.weight(.medium)).fixedSize(horizontal: false, vertical: true)
                Text(verbatim: error ?? subtitle)
                    .font(.caption).foregroundStyle(error == nil ? Color.secondary : Color.orange)
                    .lineLimit(error == nil ? 2 : nil)
                    .truncationMode(.middle)
                if busy, let progress { ProgressView(progress).progressViewStyle(.linear) }
            }
            Spacer(minLength: 0)
            Button(action: download) {
                Group {
                    if busy { ProgressView().controlSize(.small) }
                    else { Image(systemName: complete ? "checkmark.circle.fill" : "arrow.down.circle")
                            .font(.title2).foregroundStyle(tint) }
                }
                .frame(width: 44, height: 44)
                .contentShape(.rect)
            }
            .buttonStyle(LibraryPressStyle())
            .accessibilityLabel(complete ? "Downloaded \(title)" : "Download \(title)")
        }
        .padding(.leading, 8).padding(.vertical, 4)
        .background(.primary.opacity(0.06), in: .rect(cornerRadius: 14))
    }
}

private struct GameSaveRows: View {
    let serial: String
    let highlight: Color
    let addOns: GameAddOnCatalog
    var onBusyChanged: (Bool) -> Void
    let showsManager: Bool
    let manage: () -> Void
    @State private var saves: [CommunitySave] = []
    @State private var unavailable = false
    @State private var loading = true
    @State private var retry = 0
    @State private var saved = Set<String>()
    @State private var active: String?
    @State private var failure: String?
    @State private var failedID: String?
    @State private var download: Task<Void, Never>?
    @State private var progress: Progress?

    var body: some View {
        LazyVStack(alignment: .leading, spacing: 8) {
            HStack {
                AddOnHeading(title: "Online Saves", count: saves.count, tint: highlight)
                if showsManager {
                    Button("Manage", action: manage)
                        .font(.caption.bold()).foregroundStyle(highlight).frame(minHeight: 36)
                        .disabled(active != nil)
                        .controllerAccessibilityActionTarget(id: "addons.saves", label: "Manage PS2 Saves", action: manage)
                }
            }
            if serial.isEmpty { Text("No disc serial found.").font(.caption) }
            else if loading { ProgressView("Checking save catalogs…").font(.caption) }
            else if saves.isEmpty && !unavailable {
                Text("No saves for this disc serial.").font(.caption).foregroundStyle(.secondary)
            }
            if unavailable {
                Button("Some save sources are offline. Retry") { retry += 1 }.font(.caption)
                    .controllerAccessibilityActionTarget(id: "addons.saves.retry", label: "Retry Online Saves") { retry += 1 }
            }
            ForEach(saves) { save in
                let label = displayLabel(for: save)
                GameDownloadRow(title: label.title, subtitle: label.subtitle,
                    symbol: "memorychip", tint: highlight, busy: active == save.id,
                    complete: saved.contains(save.id), error: failedID == save.id ? failure : nil,
                    progress: active == save.id ? progress : nil) {
                        failedID = nil
                        start(save)
                    }
                    .disabled(active != nil || saved.contains(save.id))
                    .controllerAccessibilityActionTarget(id: "addons.save.\(save.id)", label: "Download \(label.title)") {
                        if !saved.contains(save.id) { start(save) }
                    }
            }
            if !saved.isEmpty {
                Text(showsManager ? "Open Manage to create a card from Downloads." : "Saved to Downloads in the PS2 Saves manager.")
                    .font(.caption)
            }
        }
        .task(id: "\(serial).\(retry)") { await load() }
        .onChange(of: active != nil, initial: true) { _, busy in onBusyChanged(busy) }
        .onDisappear { download?.cancel() }
    }

    /// Apollo often repeats the disc ID and appends the raw export filename.
    /// Keep the filename for distinguishing saves with identical descriptions.
    private func displayLabel(for save: CommunitySave) -> (title: String, subtitle: String) {
        let source = save.source.rawValue
        guard save.source == .apollo else { return (save.title, source) }
        var title = save.title
        if let colon = title.firstIndex(of: ":"), title[..<colon].contains(serial) {
            title = String(title[title.index(after: colon)...]).trimmingCharacters(in: .whitespaces)
        }
        if title.hasSuffix(")"), let start = title.range(of: " (", options: .backwards) {
            let filename = String(title[start.upperBound...].dropLast())
            let description = String(title[..<start.lowerBound])
            if !description.isEmpty, !filename.isEmpty, filename.contains(".") {
                return (description, source + " · " + filename)
            }
        }
        return (title.isEmpty ? save.title : title, source)
    }

    private func start(_ save: CommunitySave) {
        guard active == nil else { return }
        active = save.id
        let tracker = Progress(totalUnitCount: 1)
        progress = tracker
        download = Task { @MainActor in
            defer { active = nil; progress = nil; download = nil }
            do {
                _ = try await PS2SaveCatalog.shared.download(save, serial: serial, progress: tracker)
                saved.insert(save.id)
            } catch SaveFailure.duplicate { saved.insert(save.id) }
            catch {
                guard !Task.isCancelled else { return }
                failure = error.localizedDescription
                failedID = save.id
            }
        }
    }

    private func load() async {
        guard !serial.isEmpty else { loading = false; return }
        loading = true
        unavailable = false
        let disc = serial
        let force = retry > 0
        await withTaskGroup(of: (SaveSource, [CommunitySave]?).self) { group in
            for source in SaveSource.allCases {
                group.addTask {
                    (source, try? await PS2SaveCatalog.shared.search(source, serial: disc, refresh: force))
                }
            }
            var results: [SaveSource: [CommunitySave]] = [:]
            for await (source, rows) in group {
                guard !Task.isCancelled else { return }
                if let rows { results[source] = rows }
            }
            guard !Task.isCancelled else { return }
            saves = SaveSource.allCases.flatMap { results[$0] ?? [] }
            unavailable = results.count != SaveSource.allCases.count
            addOns.updateSaveCount(saves.count, serial: disc, incomplete: unavailable)
            loading = false
        }
    }
}

#Preview("Game add-on rows") {
    VStack {
        GameDownloadRow(title: "Widescreen", subtitle: "16:9", symbol: "rectangle.expand.vertical",
                           tint: .cyan, busy: false, complete: false, error: nil) {}
        GameDownloadRow(title: "Infinite Magic", subtitle: "Magic", symbol: "sparkles",
                           tint: .cyan, busy: false, complete: true, error: nil) {}
        GameDownloadRow(title: "Memory card", subtitle: "Save", symbol: "memorychip",
                           tint: .cyan, busy: false, complete: false, error: "Source unavailable") {}
    }.padding().preferredColorScheme(.dark)
}

