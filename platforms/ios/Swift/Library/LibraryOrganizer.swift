// SPDX-License-Identifier: GPL-3.0+
import SwiftUI
import UniformTypeIdentifiers
import PhotosUI
import ImageIO

/// Keep offline games in the layout. The library may start with a partial
/// scan, and a disconnected external drive should not dissolve its folders.
struct ImportLayout: Codable, Equatable {
    struct Folder: Codable, Equatable, Identifiable {
        var id: String = "folder:" + UUID().uuidString
        var name = "New Folder"
        var theme: String?
        var customColor: SavedPaletteColor?
        var transparency: Double?
        var coverGame: String?
        var artwork: UUID?
        var symbol: String?
        var members: [String]
    }

    var order: [String] = []
    var folders: [String: Folder] = [:]

    mutating func include(_ ids: [String]) {
        var known = Set(order)
        for folder in folders.values { known.formUnion(folder.members) }
        for id in ids where known.insert(id).inserted { order.append(id) }
    }

    // Place a new folder at the first selected game, in library (not tap) order.
    // Ignore stale keys if the library changed during selection.
    mutating func insert(_ folder: Folder, selected: Set<String>) -> Bool {
        guard folders[folder.id] == nil else { return false }
        var folder = folder
        folder.members = order.filter { selected.contains($0) && folders[$0] == nil }
        guard let first = folder.members.first, let index = order.firstIndex(of: first) else { return false }
        let keys = Set(folder.members)
        order.removeAll { keys.contains($0) }
        order.insert(folder.id, at: index)
        folders[folder.id] = folder
        return true
    }

    mutating func move(_ source: String, beside target: String, after: Bool, in folder: String?) {
        var items = folder.flatMap { folders[$0]?.members } ?? order
        guard source != target, items.contains(source), items.contains(target) else { return }
        items.removeAll { $0 == source }
        guard let index = items.firstIndex(of: target) else { return }
        items.insert(source, at: index + (after ? 1 : 0))
        if let folder { folders[folder]?.members = items } else { order = items }
    }

    mutating func group(_ source: String, with target: String) -> Folder? {
        guard source != target, order.contains(source), order.contains(target), folders[source] == nil else { return nil }
        order.removeAll { $0 == source }
        if folders[target] != nil {
            folders[target]?.members.append(source)
            return nil
        }
        let folder = Folder(members: [target, source])
        if let index = order.firstIndex(of: target) { order[index] = folder.id }
        folders[folder.id] = folder
        return folder
    }

    mutating func release(_ game: String, from id: String) {
        guard let index = order.firstIndex(of: id), folders[id]?.members.contains(game) == true else { return }
        folders[id]?.members.removeAll { $0 == game }
        if folders[id]?.coverGame == game { folders[id]?.coverGame = nil }
        order.insert(game, at: index + 1)
        if folders[id]?.members.isEmpty == true { dissolve(id) }
    }

    mutating func dissolve(_ id: String) {
        guard let index = order.firstIndex(of: id), let folder = folders.removeValue(forKey: id) else { return }
        order.replaceSubrange(index...index, with: folder.members)
    }
}

extension ISOEntry {
    var importKey: String {
        // iOS changes the sandbox prefix on updates. Never key local games by that prefix.
        isExternal ? "external:" + bootName : "local:" + name
    }
}


/// A folder is a presentation item, never a bootable ISO. The complete library
/// remains available to launch, metadata, running-game and import operations.
enum LibraryItem: Identifiable, Equatable {
    case game(ISOEntry)
    case folder(ImportLayout.Folder, [ISOEntry])

    var id: String {
        switch self {
        case .game(let game): game.id
        case .folder(let folder, _): folder.id
        }
    }

    var game: ISOEntry? {
        if case .game(let value) = self { return value }
        return nil
    }

    var layoutKey: String { game?.importKey ?? id }
}

@MainActor @Observable
final class LibraryArrangement {
    var dragEditing = false
    var cardDragActive = false
    private static let key = "ARMSX2.fileImport.layout.v1"
    private(set) var layout = ImportLayout()
    @ObservationIgnored private weak var editHistory: LibraryLayoutHistory?
    @ObservationIgnored private var retiredArtwork: Set<UUID> = []
    var hasUngroupedGames: Bool { rootItems.contains { $0.game != nil } }
    private(set) var items: [LibraryItem] = []
    private(set) var keys: [String] = []
    private(set) var indices: [String: Int] = [:]
    private(set) var current: String?
    private(set) var rootItems: [LibraryItem] = []
    private(set) var switchingFolder = false
    @ObservationIgnored private var switchTask: Task<Void, Never>?
    private(set) var lookup: [String: ISOEntry] = [:]
    private(set) var themes: [FolderThemeOption] = []
    private var persisted: ImportLayout
    var opened: ImportLayout.Folder? { current.flatMap { layout.folders[$0] } }

    init() {
        persisted = UserDefaults.standard.data(forKey: Self.key)
            .flatMap { try? JSONDecoder().decode(ImportLayout.self, from: $0) } ?? ImportLayout()
    }

    func reload(_ games: [ISOEntry]) {
        lookup = Dictionary(games.map { ($0.importKey, $0) }, uniquingKeysWith: { first, _ in first })
        layout = persisted
        layout.include(games.map(\.importKey))
        rebuild()
    }

    func beginEditing(_ history: LibraryLayoutHistory) {
        editHistory = history
        history.begin(in: self)
    }

    func endEditing(cancel: Bool) {
        if cancel { editHistory?.cancel() }
        editHistory = nil
        // An undo snapshot may still reference a replaced or dissolved folder cover.
        FolderArtwork.discard(retiredArtwork.subtracting(layout.folders.values.compactMap(\.artwork)))
        retiredArtwork.removeAll()
    }

    func save(_ next: ImportLayout, record: Bool = true) {
        guard next != layout, let data = try? JSONEncoder().encode(next) else { return }
        let expired = Set(layout.folders.values.compactMap(\.artwork))
            .subtracting(next.folders.values.compactMap(\.artwork))
        if editHistory != nil { retiredArtwork.formUnion(expired) }
        else { FolderArtwork.discard(expired) }
        persisted = next
        layout = next
        UserDefaults.standard.set(data, forKey: Self.key)
        rebuild()
        if record { editHistory?.record() }
    }

    func open(_ id: String?) {
        guard id != current else { return }
        switchTask?.cancel()
        // Do not inherit a swipe or button spring into the scroll content.
        withTransaction(Transaction(animation: nil)) {
            switchingFolder = SettingsStore.shared.appearance.folderAnimation
            current = id
            selectPage()
        }
        guard switchingFolder else { return }
        switchTask = Task { @MainActor [weak self] in
            do { try await Task.sleep(for: .milliseconds(350)) } catch { return }
            self?.switchingFolder = false
        }
    }

    private func rebuild() {
        if opened?.members.contains(where: { lookup[$0] != nil }) != true { current = nil }
        if !layout.folders.isEmpty { prepareThemes() }
        rootItems = layout.order.compactMap { key in
            if let game = lookup[key] { return .game(game) }
            guard let folder = layout.folders[key] else { return nil }
            let members = folder.members.compactMap { lookup[$0] }
            return members.isEmpty ? nil : .folder(folder, members)
        }
        selectPage()
    }

    private func selectPage() {
        items = opened?.members.compactMap { key in
            lookup[key].map(LibraryItem.game)
        } ?? rootItems
        keys = items.map(\.layoutKey)
        indices = Dictionary(keys.enumerated().map { ($1, $0) }, uniquingKeysWith: min)
    }

    func prepareThemes() {
        if themes.isEmpty { themes = FolderThemeOption.spectrum() }
    }

    func tint(_ folder: ImportLayout.Folder?) -> Color? {
        if let color = folder?.customColor { return color.color }
        guard let theme = folder?.theme else { return nil }
        return themes.first { $0.selection.id == theme }?.color
    }
}

private enum ImportZone { case before, group, after, release }

private struct ImportHover: Equatable {
    let target: String
    let zone: ImportZone
}

// A drag may end outside every drop target. The provider owns this token
// until UIKit finishes the session, including cancellation and interruptions.
private final class ImportDragLifetime: Sendable {
    let onEnd: @MainActor @Sendable () -> Void
    init(_ onEnd: @escaping @MainActor @Sendable () -> Void) { self.onEnd = onEnd }
    deinit { Task { @MainActor [onEnd] in onEnd() } }
}

@MainActor @Observable
private final class LibraryDrag {
    private(set) var source: String?
    private(set) var hover: ImportHover?
    private(set) var candidate: String?
    private(set) var armed = false
    @ObservationIgnored private var inside: String?
    @ObservationIgnored private var generation = 0
    @ObservationIgnored private var dwell: Task<Void, Never>?
    @ObservationIgnored private var exit: Task<Void, Never>?
    @ObservationIgnored private var deadline: ContinuousClock.Instant?

    func begin(_ key: String) -> NSItemProvider {
        clear()
        source = key
        let lifetime = ImportDragLifetime { [weak self, generation] in
            guard let self, self.generation == generation else { return }
            self.clear()
        }
        let item = NSItemProvider()
        item.registerDataRepresentation(forTypeIdentifier: ImportDrop.type, visibility: .ownProcess) { [lifetime] reply in
            withExtendedLifetime(lifetime) { reply(Data([1]), nil) }
            return nil
        }
        return item
    }

    func clear() {
        generation &+= 1
        source = nil
        resetHover()
    }

    private func resetHover() {
        exit?.cancel()
        inside = nil
        armed = false
        dwell?.cancel()
        deadline = nil
        candidate = nil
        hover = nil
    }

    // The source occupies the insertion gap. As its neighbours slide, the
    // drop can transfer to that gap without the finger leaving the same slot.
    func update(_ position: ImportHover, centered: Bool) {
        guard let source else { return }
        exit?.cancel()
        inside = position.target
        let slot: ImportHover
        if position.target == source {
            guard let hover, hover.zone != .release else { resetHover(); return }
            slot = hover
        } else {
            slot = position
        }
        if centered && candidate == slot.target { return }
        cancelDwell()
        if hover != slot { hover = slot }
        guard centered else { return }
        candidate = slot.target
        let until = ContinuousClock.now.advanced(by: .milliseconds(500))
        deadline = until
        dwell = Task { [weak self] in
            do { try await Task.sleep(until: until, clock: .continuous) } catch { return }
            guard let self, self.candidate == slot.target else { return }
            self.armed = true
        }
    }

    private func cancelDwell() {
        guard candidate != nil else { return }
        armed = false
        dwell?.cancel()
        candidate = nil
        deadline = nil
    }

    func leave(_ key: String) {
        guard key == inside else { return }
        // SwiftUI sends exit and enter in either order during a slot change.
        exit?.cancel()
        exit = Task { [weak self] in
            do { try await Task.sleep(for: .milliseconds(45)) } catch { return }
            self?.cancelDwell()
            do { try await Task.sleep(for: .milliseconds(105)) } catch { return }
            self?.resetHover()
        }
    }

    func destination(centered: Bool) -> ImportHover? {
        guard let hover else { return nil }
        if centered, candidate == hover.target, let deadline, ContinuousClock.now >= deadline {
            return ImportHover(target: hover.target, zone: .group)
        }
        return hover
    }

    func preview(_ items: [LibraryItem]) -> [LibraryItem] {
        guard let source, let hover, hover.zone == .before || hover.zone == .after,
              let from = items.firstIndex(where: { $0.layoutKey == source }),
              let to = items.firstIndex(where: { $0.layoutKey == hover.target }) else { return items }
        let index = to + (hover.zone == .after ? 1 : 0) - (from < to ? 1 : 0)
        guard from != index else { return items }
        var result = items
        result.insert(result.remove(at: from), at: index)
        return result
    }
}

private struct ImportDrop: DropDelegate {
    static let type = "org.armsx2.local-import-tile"
    let target: String
    let size: CGSize
    let rtl: Bool
    let allowGroup: Bool
    var release = false
    var row = false
    let drag: LibraryDrag
    let arrangement: LibraryArrangement
    let finish: (String, ImportHover) -> Void

    func validateDrop(info: DropInfo) -> Bool {
        drag.source != nil && info.hasItemsConforming(to: [Self.type])
    }

    private func update(_ info: DropInfo) -> Bool {
        if release {
            drag.update(ImportHover(target: target, zone: .release), centered: false)
            return false
        }
        let x = info.location.x / max(size.width, 1)
        let y = info.location.y / max(size.height, 1)
        let middle = (0.21...0.79).contains(x) && (0.16...0.84).contains(y)
        let forward = (arrangement.indices[drag.source ?? ""] ?? 0) < (arrangement.indices[target] ?? 0)
        let after = middle ? forward : (row ? y >= 0.5 : (x >= 0.5) != rtl)
        let centered = middle && allowGroup
        drag.update(ImportHover(target: target, zone: after ? .after : .before), centered: centered)
        return centered
    }

    func dropEntered(info: DropInfo) { _ = update(info) }
    func dropExited(info: DropInfo) { drag.leave(target) }
    func dropUpdated(info: DropInfo) -> DropProposal? {
        _ = update(info)
        return DropProposal(operation: .move)
    }

    func performDrop(info: DropInfo) -> Bool {
        guard let source = drag.source, validateDrop(info: info) else { return false }
        let centered = update(info)
        defer { drag.clear() }
        guard let destination = drag.destination(centered: centered),
              arrangement.keys.contains(source),
              release ? destination.zone == .release : arrangement.keys.contains(destination.target)
        else { return false }
        finish(source, destination)
        return true
    }
}

private struct ImportTile<Label: View>: View {
    let id: String
    let editor: LibraryEditSession
    let arrangement: LibraryArrangement
    var row = false
    let finish: (String, ImportHover) -> Void
    // Library games keep the same card mounted when editing switches on/off.
    var libraryGameTap: (() -> Void)?
    var allowsDragging = true
    @ViewBuilder var label: () -> Label
    @Environment(\.layoutDirection) private var direction
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    @Environment(\.uiAccentColour) private var accent
    @State private var size = CGSize(width: 104, height: 146)

    var body: some View {
        let drag = editor.drag
        let grouping = arrangement.current == nil && drag.source.map { arrangement.layout.folders[$0] == nil } == true
        let gap = drag.source == id && drag.hover != nil && drag.hover?.zone != .release
        let armed = gap && drag.armed
        let tile = label()
            .onGeometryChange(for: CGSize.self, of: { $0.size }) { size = $0 }
            .opacity(gap ? 0.06 : 1)
            .overlay {
                if gap {
                    RoundedRectangle(cornerRadius: 18)
                        .fill(accent.opacity(armed ? 0.45 : 0.09))
                        .strokeBorder(accent.opacity(0.9), style: StrokeStyle(lineWidth: 2, dash: armed ? [] : [6, 5]))
                        .overlay {
                            if drag.candidate != nil {
                                Image(systemName: armed ? "folder.badge.plus" : "rectangle.portrait.dashed")
                                    .font(.title.bold())
                                    .contentTransition(.symbolEffect(.replace))
                            }
                        }
                        .allowsHitTesting(false)
                }
            }
            .scaleEffect(armed && !reduceMotion ? 1.05 : 1)
            .animation(reduceMotion ? nil : .spring(duration: 0.29, bounce: 0.22), value: armed)
            .contentShape(Rectangle())
        if let libraryGameTap {
            tile.overlay {
                if editor.active && editor.folderDraft == nil {
                    dragSurface(Color.clear.contentShape(Rectangle()).onTapGesture(perform: libraryGameTap),
                                grouping: grouping)
                        .accessibilityHidden(true)
                }
            }
        } else if allowsDragging {
            dragSurface(tile, grouping: grouping)
        } else {
            tile
        }
    }

    private func dragSurface(_ surface: some View, grouping: Bool) -> some View {
        surface
            .onDrag {
                editor.drag.begin(id)
            } preview: {
                label().frame(width: max(104, min(size.width, 280))).padding(9)
                    .glassSurface(tint: accent.opacity(0.2), clear: true, forceClear: true, cornerRadius: 22)
                    .scaleEffect(reduceMotion ? 1 : 1.09)
                    .padding(14)
            }
            .onDrop(of: [ImportDrop.type], delegate: ImportDrop(
                target: id, size: size, rtl: direction == .rightToLeft,
                allowGroup: grouping, row: row, drag: editor.drag, arrangement: arrangement, finish: finish
            ))
    }
}

@Observable @MainActor
final class LibraryFolderDraft {
    var folder: ImportLayout.Folder
    var photo: Data?
    var selected: Set<String> = []
    var photoFailed = false

    init(folder: ImportLayout.Folder, photo: Data?) {
        self.folder = folder
        self.photo = photo
    }

    func toggle(_ key: String) {
        if !selected.insert(key).inserted { selected.remove(key) }
    }

    func available(in arrangement: LibraryArrangement) -> Set<String> {
        selected.intersection(arrangement.layout.order).filter { arrangement.lookup[$0] != nil }
    }
}

@Observable @MainActor
final class LibraryEditSession {
    var active = false
    var folderDraft: LibraryFolderDraft?

    func addFolder() {
        guard folderDraft == nil, !presenting else { return }
        editing = ImportLayout.Folder(name: "", members: [])
    }

    func finishFolder(in arrangement: LibraryArrangement) {
        guard let draft = folderDraft else { return }
        var next = arrangement.layout
        guard next.insert(draft.folder, selected: draft.available(in: arrangement)) else { return }
        // Persist the thumbnail only once the user has committed the selection.
        if let photo = draft.photo {
            do { next.folders[draft.folder.id]?.artwork = try FolderArtwork.store(photo) }
            catch { draft.photoFailed = true; return }
        }
        arrangement.save(next)
        folderDraft = nil
    }
    var showMacroStudio = false
    var showsLayoutTools = true
    var selected: ISOEntry?
    var editing: ImportLayout.Folder?
    fileprivate let drag = LibraryDrag()

    func items(in arrangement: LibraryArrangement, root: Bool = false) -> [LibraryItem] {
        if root && arrangement.current != nil { return arrangement.rootItems }
        return drag.preview(arrangement.items)
    }

    var insertionTarget: String? {
        drag.hover.map { ($0.zone == .after ? "after:" : "before:") + $0.target }
    }
    let catalog = GameCatalogIndex()
    var isDragging: Bool { drag.source != nil }
    var presenting: Bool { selected != nil || editing != nil || showMacroStudio }

    func setActive(_ enabled: Bool) {
        active = enabled
        if !enabled {
            showsLayoutTools = true
            drag.clear()
            selected = nil
            editing = nil
        }
    }

    fileprivate func move(_ source: String, to position: ImportHover, in arrangement: LibraryArrangement) {
        var next = arrangement.layout
        if position.zone == .release, let current = arrangement.current {
            next.release(source, from: current)
            arrangement.save(next)
            arrangement.open(nil)
        } else if position.zone == .group && arrangement.current == nil && next.folders[source] == nil {
            let created = next.group(source, with: position.target)
            arrangement.save(next)
            if let created { editing = created }
        } else {
            next.move(source, beside: position.target, after: position.zone == .after, in: arrangement.current)
            arrangement.save(next)
        }
    }
}

struct LibraryItemMenu: View {
    let key: String
    let arrangement: LibraryArrangement
    let editor: LibraryEditSession
    var properties: (() -> Void)?
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    private func move(_ target: String, _ zone: ImportZone) {
        withAnimation(reduceMotion ? nil : .spring(duration: 0.39, bounce: 0.16)) {
            editor.move(key, to: ImportHover(target: target, zone: zone), in: arrangement)
        }
    }

    var body: some View {
        let ids = arrangement.keys
        let folder = arrangement.layout.folders[key]
        Menu {
            if let properties, folder == nil {
                Button("Game Properties", systemImage: "info.circle", action: properties)
            }
            if let folder {
                Button("Customize Folder", systemImage: "paintpalette") { editor.editing = folder }
            } else if let current = arrangement.current {
                Button("Move Out of Folder", systemImage: "folder.badge.minus") { move(current, .release) }
            } else if ids.count > 1 {
                Menu("Group With…", systemImage: "folder.badge.plus") {
                    ForEach(ids.filter { $0 != key }, id: \.self) { target in
                        Button(arrangement.layout.folders[target]?.name ?? arrangement.lookup[target]?.displayName ?? "") {
                            move(target, .group)
                        }
                    }
                }
            }
            if let index = ids.firstIndex(of: key) {
                if index > 0 {
                    Button("Move Left", systemImage: "arrow.left") { move(ids[index - 1], .before) }
                    Button("Move to Front", systemImage: "arrow.up.to.line") { move(ids[0], .before) }
                }
                if index + 1 < ids.count {
                    Button("Move Right", systemImage: "arrow.right") { move(ids[index + 1], .after) }
                    Button("Move to End", systemImage: "arrow.down.to.line") { move(ids[ids.count - 1], .after) }
                }
            }
        } label: {
            Image(systemName: "ellipsis").font(.headline)
                .foregroundStyle(.primary)
                .frame(width: 32, height: 32)
                .glassSurface(interactive: true, cornerRadius: 16)
                .frame(width: 44, height: 44)
        }
        .buttonStyle(.plain)
        .accessibilityLabel("Arrange \(arrangement.lookup[key]?.displayName ?? folder?.name ?? "")")
    }
}

private func libraryCardTransition(inFolder: Bool, index: Int, reduced: Bool) -> AnyTransition {
    guard !reduced else { return .opacity }
    // Only the flying artwork travels. Card glass, labels and favorite stars
    // fade at their final coordinates in both directions.
    let phase = Double(min(index, 5)) * 0.026
    return .asymmetric(
        insertion: .opacity.animation(.easeOut(duration: 0.26).delay((inFolder ? 0.10 : 0.04) + phase)),
        removal: .opacity.animation(.easeIn(duration: 0.16))
    )
}

struct LibraryArrangeTile: ViewModifier {
    let item: LibraryItem
    let controller: GameLibraryControllerCoordinator
    var row = false
    @Environment(\.uiAccentColour) private var accent
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    func body(content: Content) -> some View {
        @Bindable var editor = controller.editor
        let arrangement = controller.library.arrangement
        let key = item.layoutKey
        ImportTile(id: key, editor: editor, arrangement: arrangement, row: row,
                   finish: { source, target in
                       withAnimation(reduceMotion ? nil : .spring(duration: 0.38, bounce: 0.16)) {
                           editor.move(source, to: target, in: arrangement)
                       }
                   }, libraryGameTap: item.game.map { game in
                       { if editor.active { controller.activateLibraryCard(game) } }
                   }, allowsDragging: editor.active && editor.folderDraft == nil) {
            content
        }
        .allowsHitTesting(editor.folderDraft == nil)
        .accessibilityHidden(editor.folderDraft != nil)
        .opacity(editor.folderDraft != nil && item.game == nil ? 0.38 : 1)
        .overlay {
            if let draft = editor.folderDraft, let game = item.game, arrangement.current == nil {
                LibraryFolderChoice(game: game, draft: draft, accent: arrangement.tint(draft.folder) ?? accent)
            }
        }
        .anchorPreference(key: LibraryResizeAnchors.self, value: .bounds) { bounds in
            editor.active && editor.folderDraft == nil && !editor.isDragging
                ? [LibraryResizeAnchor(id: key, bounds: bounds)] : []
        }
        .transition(.opacity)
        .modifier(LibraryCardMotion(index: arrangement.indices[key] ?? 0,
                                    paused: editor.active || editor.folderDraft != nil))
        .accessibilityAction(named: "Arrange Game Library") { controller.setArranging(true) }
    }
}

private enum FolderArtwork {
    static func url(_ id: UUID) -> URL {
        URL.applicationSupportDirectory.appending(path: "LibraryFolderCovers/\(id.uuidString).jpg")
    }

    static func discard(_ ids: Set<UUID>) {
        for id in ids { try? FileManager.default.removeItem(at: url(id)) }
    }

    static func makeThumbnail(_ data: Data) async throws -> Data {
        let options: [CFString: Any] = [
            kCGImageSourceCreateThumbnailFromImageAlways: true,
            kCGImageSourceCreateThumbnailWithTransform: true,
            kCGImageSourceThumbnailMaxPixelSize: 900
        ]
        guard let source = CGImageSourceCreateWithData(data as CFData, nil),
              let scaled = CGImageSourceCreateThumbnailAtIndex(source, 0, options as CFDictionary),
              let jpeg = UIImage(cgImage: scaled).jpegData(compressionQuality: 0.86) else {
            throw CocoaError(.fileReadCorruptFile)
        }
        return jpeg
    }

    static func store(_ data: Data) throws -> UUID {
        let id = UUID()
        let path = url(id)
        try FileManager.default.createDirectory(at: path.deletingLastPathComponent(), withIntermediateDirectories: true)
        try data.write(to: path, options: .atomic)
        return id
    }
}

private struct FolderArt: View {
    let folder: ImportLayout.Folder
    let games: [ISOEntry]
    let tint: Color
    var draft: UIImage?
    var cornerRadius: CGFloat = 11
    var sidePadding: CGFloat = 12
    var overhang: CGFloat = 6
    var preferredWidth: CGFloat?
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    var body: some View {
        GeometryReader { proxy in
            let width = max(1, preferredWidth ?? proxy.size.width)
            let height = max(1, proxy.size.height)
            let featured = games.first { $0.importKey == folder.coverGame }
            ZStack {
                if let draft {
                    Image(uiImage: draft).resizable().scaledToFill()
                        .frame(width: width, height: height).clipShape(.rect(cornerRadius: cornerRadius))
                } else if let id = folder.artwork {
                    CoverThumbnailView(gameName: folder.name, coverURL: FolderArtwork.url(id),
                        coverSignature: id.uuidString, width: width, height: height,
                        cornerRadius: cornerRadius, placeholderTint: tint)
                } else if let featured {
                    CoverThumbnailView(gameName: featured.name, coverURL: featured.coverURL,
                        coverSignature: featured.coverSignature, width: width, height: height,
                        cornerRadius: cornerRadius, placeholderTint: tint)
                } else if games.isEmpty {
                    Image(systemName: folder.symbol ?? "folder.fill")
                        .resizable().scaledToFit().padding(12)
                        .foregroundStyle(tint.gradient)
                        .contentTransition(.symbolEffect(.replace))
                } else {
                    let cards = Array(games.prefix(3))
                    let fan = cards.count > 1
                    let w = min(width * (fan ? 0.82 : 0.90), height * (fan ? 0.67 : 0.69))
                    // At 10°, the projected half-width of a 1:1.42 cover is 0.616w.
                    // Limit the fan to its share of the gap between adjacent cards.
                    let spread = min(w * 0.45, max(0, proxy.size.width / 2 + sidePadding + overhang - w * 0.616))
                    ForEach(Array(cards.enumerated().reversed()), id: \.element.id) { index, game in
                        let side: CGFloat = index == 0 ? 0 : index == 1 ? -1 : 1
                        CoverThumbnailView(gameName: game.name, coverURL: game.coverURL, coverSignature: game.coverSignature,
                                           width: w, height: w * 1.42, cornerRadius: cornerRadius, placeholderTint: tint)
                            .shadow(color: .black.opacity(0.44), radius: 4, y: 3)
                            .rotationEffect(.degrees(Double(side) * 10))
                            .offset(x: side * spread, y: index == 0 ? 0 : 4)
                            .zIndex(Double(cards.count - index))
                            .transition(reduceMotion ? .opacity : .scale(scale: 0.65).combined(with: .opacity))
                    }
                }
            }
            .frame(width: width, height: height)
            .frame(width: proxy.size.width)
        }
        .environment(\.uiAccentColour, tint)
        .accessibilityHidden(true)
    }
}

private struct FolderFace: View {
    let folder: ImportLayout.Folder
    let games: [ISOEntry]
    let color: Color
    let height: CGFloat
    let row: Bool
    var style: GameLibraryCardStyle?
    var metrics: GameLibraryCoverFlowMetrics?
    var draft: UIImage?
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    var pressed = false

    var body: some View {
        let textSpacing = style?.resolvedGameCardTextSpacingScale ?? 1
        let radius = style?.resolvedGameCardCornerRadius ?? 20
        let scale = style?.resolvedGameCardScale ?? 1
        let width = metrics?.coverWidth ?? (row ? 58 : 126) * scale * (style?.resolvedGameCardWidthScale ?? 1)
        let artHeight = metrics?.coverHeight ?? (row ? 87 : 189) * scale * (style?.resolvedGameCardHeightScale ?? 1)
        let horizontal = metrics?.cardHorizontalPadding ?? 12 * (style?.resolvedGameCardContentPaddingScale ?? 1)
        let vertical = metrics?.cardVerticalPadding ?? (row ? 8 : 12) * (style?.resolvedGameCardVerticalPaddingScale ?? 1)
        let layout = row ? AnyLayout(HStackLayout(spacing: 12 * textSpacing))
                         : AnyLayout(VStackLayout(spacing: metrics?.cardSpacing ?? 10 * textSpacing))
        let opacity = 1 - min(1, max(0, folder.transparency ?? 0.52))
        let lift = pressed && !reduceMotion
        layout {
            FolderArt(folder: folder, games: games, tint: color, draft: draft,
                      cornerRadius: style?.resolvedGameCoverCornerRadius ?? 11,
                      sidePadding: horizontal, overhang: min(8, 6 * (style?.resolvedGameCardGapScale ?? 1)),
                      preferredWidth: style == nil ? nil : width)
                .frame(width: row && style != nil ? width : nil, height: style == nil ? nil : artHeight)
                .opacity(style?.resolvedGameCoverOpacity ?? 1)
                .shadow(color: .black.opacity(0.20), radius: 8 * (style?.resolvedGameCoverShadowStrength ?? 1))
            if style?.hideGameName != true || style?.hideGameInfo != true {
                labels
            }
        }
        .padding(.horizontal, horizontal)
        .padding(.vertical, vertical)
        .frame(maxWidth: .infinity)
        .frame(height: height, alignment: row ? .leading : .top)
        .background {
            RoundedRectangle(cornerRadius: radius)
                .fill(LinearGradient(colors: [color.opacity(opacity), color.opacity(opacity * 0.3)],
                                     startPoint: .topLeading, endPoint: .bottomTrailing))
                .overlay {
                    RoundedRectangle(cornerRadius: radius)
                        .strokeBorder(LinearGradient(colors: [.white.opacity(lift ? 0.85 : 0.45), .clear, color],
                                                     startPoint: .topLeading, endPoint: .bottomTrailing))
                }
                .opacity(min(1, opacity * 3))
        }
        // The glass compositor must own the complete card, including its artwork.
        .glassSurface(tint: color.opacity(opacity * 0.23), interactive: true, clear: true,
                      forceClear: false, isEnabled: opacity > 0, cornerRadius: radius)
        .contentShape(.rect(cornerRadius: radius))
        .animation(reduceMotion ? nil : .spring(duration: 0.36, bounce: 0.21), value: pressed)

    }
    @Environment(\.uiCardTitleColour) private var titleColour
    @Environment(\.uiCardSubtitleColour) private var subtitleColour

    private var labels: some View {
        VStack(alignment: row ? .leading : .center, spacing: 4 * (style?.resolvedGameCardTextSpacingScale ?? 1)) {
            if style?.hideGameName != true {
                Label(folder.name, systemImage: folder.symbol ?? "folder.fill")
                    .font(.system(size: (row ? 17 : 15) * (style?.resolvedGameNameTextScale ?? 1), weight: .semibold))
                    .foregroundStyle(titleColour)
                    .lineLimit(style?.gameNameLineLimit ?? 2)
                    .minimumScaleFactor(0.75)
                    .multilineTextAlignment(row ? .leading : .center)
            }
            if style?.hideGameInfo != true {
                Text("\(games.count) games")
                    .font(.system(size: (row ? 13 : 11) * (style?.resolvedGameInfoTextScale ?? 1)))
                    .foregroundStyle(subtitleColour)
                    .monospacedDigit()
                    .lineLimit(1)
            }
        }
        .frame(maxWidth: .infinity, alignment: row ? .leading : .center)
    }
}

private struct FolderPressStyle: ButtonStyle {
    let folder: ImportLayout.Folder
    let games: [ISOEntry]
    let color: Color
    let height: CGFloat
    let row: Bool
    var style: GameLibraryCardStyle?
    var metrics: GameLibraryCoverFlowMetrics?

    func makeBody(configuration: Configuration) -> some View {
        FolderFace(folder: folder, games: games, color: color, height: height, row: row,
                   style: style, metrics: metrics, pressed: configuration.isPressed)
    }
}

struct LibraryFolderButton: View {
    let folder: ImportLayout.Folder
    let games: [ISOEntry]
    let arrangement: LibraryArrangement
    var height: CGFloat = 180
    var row = false
    var style: GameLibraryCardStyle?
    var metrics: GameLibraryCoverFlowMetrics?
    @Environment(\.uiAccentColour) private var accent
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    private func open() {
        arrangement.open(folder.id)
    }

    var body: some View {
        Button(action: open) { Text(verbatim: folder.name) }
            .buttonStyle(FolderPressStyle(folder: folder, games: games, color: arrangement.tint(folder) ?? accent,
                                          height: height, row: row, style: style, metrics: metrics))
        .accessibilityLabel("\(folder.name), folder, \(games.count) games")
        .controllerAccessibilityActionTarget(id: "organizer.\(folder.id)", label: folder.name, action: open)
    }
}

struct LibraryFolderBar: View {
    let controller: GameLibraryControllerCoordinator
    @Environment(\.uiAccentColour) private var accent
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    private var motion: Animation? { reduceMotion ? nil : .spring(duration: 0.38, bounce: 0.15) }

    var body: some View {
        let arrangement = controller.library.arrangement
        @Bindable var editor = controller.editor
        if let folder = arrangement.opened {
            let tint = arrangement.tint(folder) ?? accent
            HStack(spacing: 12) {
                Button {
                    withAnimation(motion) { arrangement.open(nil) }
                } label: {
                    Label("Games", systemImage: "chevron.backward").frame(minHeight: 44)
                        .padding(.horizontal, 6)
                        .background(editor.drag.hover?.zone == .release ? accent.opacity(0.5) : .clear, in: .capsule)
                }
                .onDrop(of: [ImportDrop.type], delegate: ImportDrop(
                    target: folder.id, size: .zero, rtl: false, allowGroup: false, release: true,
                    drag: editor.drag, arrangement: arrangement,
                    finish: { key, target in
                        withAnimation(motion) { editor.move(key, to: target, in: arrangement) }
                    }))
                Button { editor.editing = folder } label: {
                    Label(folder.name, systemImage: "slider.horizontal.3").lineLimit(1)
                }
                .accessibilityHint("Customize Folder")
            }
            .buttonStyle(LibraryPressStyle())
            .font(.subheadline.bold())
            .padding(.horizontal, 14)
            .background(tint.opacity(0.24), in: .capsule)
            .overlay { Capsule().strokeBorder(tint.opacity(0.58), lineWidth: 1).allowsHitTesting(false) }
            .glassSurface(tint: tint.opacity(0.32),
                          clear: true, forceClear: true, cornerRadius: 22)
            .padding(.horizontal, 16)
            .transition(.opacity)
        }
    }
}

struct LibraryFolderSelectionToolbar: ToolbarContent {
    let editor: LibraryEditSession
    let draft: LibraryFolderDraft
    let arrangement: LibraryArrangement
    @Environment(\.uiAccentColour) private var accent

    var body: some ToolbarContent {
        ToolbarItem(placement: .topBarLeading) {
            Button("Cancel") { editor.folderDraft = nil }
        }
        ToolbarItem(placement: .principal) {
            Button { editor.editing = draft.folder } label: {
                VStack(spacing: 2) {
                    Label(draft.folder.name, systemImage: draft.folder.symbol ?? "folder.fill")
                        .font(.subheadline.bold()).lineLimit(1)
                        .foregroundStyle(arrangement.tint(draft.folder) ?? accent)
                    Text(draft.photoFailed ? "Check cover photo" : "Select Games")
                        .font(.caption2).foregroundStyle(draft.photoFailed ? Color.red : Color.secondary)
                }
            }
            .accessibilityHint("Edit folder details")
        }
        ToolbarItem(placement: .topBarTrailing) {
            let count = draft.available(in: arrangement).count
            Button("Create (\(count))") {
                editor.finishFolder(in: arrangement)
            }
            .disabled(count == 0)
        }
    }
}

private struct LibraryFolderChoice: View {
    let game: ISOEntry
    let draft: LibraryFolderDraft
    let accent: Color
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    var body: some View {
        let selected = draft.selected.contains(game.importKey)
        Button {
            draft.toggle(game.importKey)
        } label: {
            ZStack(alignment: .topLeading) {
                RoundedRectangle(cornerRadius: 18)
                    .fill(accent.opacity(selected ? 0.15 : 0))
                    .strokeBorder(accent.opacity(selected ? 1 : 0), lineWidth: 2.5)
                Image(systemName: selected ? "checkmark.circle.fill" : "folder.badge.plus")
                    .font(.system(size: 19, weight: .semibold))
                    .contentTransition(.symbolEffect(.replace))
                    .foregroundStyle(selected ? accent : .primary)
                    .frame(width: 36, height: 36)
                    .glassSurface(interactive: true, cornerRadius: 18)
                    .padding(4)
            }
            .contentShape(Rectangle())
        }
        .buttonStyle(.plain)
        .animation(reduceMotion ? nil : .snappy(duration: 0.2), value: selected)
        .accessibilityLabel(game.displayName)
        .accessibilityHint(selected ? "Remove from selection" : "Add to folder")
        .accessibilityAddTraits(selected ? .isSelected : [])
    }
}

struct LibraryEditorPresentation: ViewModifier {
    @Bindable var editor: LibraryEditSession
    let arrangement: LibraryArrangement
    let input: MenuControllerInputRouter?
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    @Environment(\.uiAccentColour) private var accent

    func body(content: Content) -> some View {
        content
            .fullScreenCover(isPresented: $editor.showMacroStudio) {
                GameLibraryForegroundPanel(maximumWidth: 820, maximumHeight: 720,
                                           onDismiss: { editor.showMacroStudio = false }) {
                    NavigationStack {
                        VirtualPadFunctionsPage(onDone: { editor.showMacroStudio = false })
                    }
                    .glassSurface(clear: false, cornerRadius: 26)
                    .environment(\.menuControllerInputRouter, input)
                }
                .presentationBackground(.clear)
                .appStatusBarHidden()
            }
            .background {
                if editor.active && editor.selected == nil {
                    GameCatalogScan(library: editor.catalog)
                }
            }
            .fullScreenCover(item: $editor.editing) { folder in
                GameLibraryForegroundPanel(maximumWidth: 680, maximumHeight: 700,
                                           onDismiss: { editor.editing = nil }) {
                    ImportFolderProperties(folder: folder, arrangement: arrangement,
                                           pendingPhoto: editor.folderDraft?.photo) { updated, photo in
                        if folder.members.isEmpty, let updated {
                            let draft = editor.folderDraft ?? LibraryFolderDraft(folder: updated, photo: photo)
                            draft.folder = updated
                            draft.photo = photo
                            draft.photoFailed = false
                            arrangement.open(nil)
                            editor.folderDraft = draft
                        } else {
                            var next = arrangement.layout
                            if let updated { next.folders[folder.id] = updated } else { next.dissolve(folder.id) }
                            withAnimation(reduceMotion ? nil : .snappy) { arrangement.save(next) }
                        }
                    }
                }
                .presentationBackground(.clear)
                .appStatusBarHidden()
                .environment(\.uiAccentColour, accent)
            }
            .fullScreenCover(item: $editor.selected) { game in
                GameAddOnSummary(game: game, addOns: editor.catalog.addOns) { editor.selected = nil }
                    // The underlying library may disappear while UIKit presents
                    // this cover. Resume unfinished lookups on the visible view.
                    .background { GameCatalogScan(library: editor.catalog) }
                    .presentationBackground(.clear)
                    .appStatusBarHidden()
                    .environment(\.menuControllerInputRouter, input)
                    .environment(\.uiAccentColour, arrangement.tint(arrangement.opened) ?? accent)
                    .environment(\.colorScheme, .dark)
                    .foregroundStyle(.white)
            }
    }
}

private struct ImportFolderProperties: View {
    @State var folder: ImportLayout.Folder
    let arrangement: LibraryArrangement
    let commit: (ImportLayout.Folder?, Data?) -> Void
    @Environment(\.dismiss) private var dismiss
    @Environment(\.uiAccentColour) private var accent
    @State private var picker: PhotosPickerItem?
    @State private var draftData: Data?
    @State private var draftImage: UIImage?
    @State private var loading = false
    @State private var failed = false

    init(folder: ImportLayout.Folder, arrangement: LibraryArrangement, pendingPhoto: Data?,
         commit: @escaping (ImportLayout.Folder?, Data?) -> Void) {
        _folder = State(initialValue: folder)
        self.arrangement = arrangement
        self.commit = commit
        _draftData = State(initialValue: pendingPhoto)
        _draftImage = State(initialValue: pendingPhoto.flatMap { UIImage(data: $0) })
    }

    private var creating: Bool { folder.members.isEmpty }
    private var games: [ISOEntry] { folder.members.compactMap { arrangement.lookup[$0] } }
    private var color: Color { arrangement.tint(folder) ?? accent }
    private var transparency: Binding<Double> {
        Binding(get: { folder.transparency ?? 0.52 }, set: { folder.transparency = $0 })
    }

    var body: some View {
        NavigationStack {
            Form {
                Section {
                    FolderFace(folder: preview, games: games, color: color, height: 156, row: false, draft: draftImage)
                        .frame(width: 145).frame(maxWidth: .infinity)
                        .listRowBackground(Color.clear)
                }
                Section {
                    TextField("Folder Name", text: $folder.name)
                        .textInputAutocapitalization(.words)
                        .submitLabel(.done)
                } footer: {
                    if creating {
                        Text("Tap Select Games, then use the folder-plus on each game to add it to this folder.")
                    }
                }
                Section("Icon") { icons }
                Section("Style") {
                    Picker("Theme Preset", selection: Binding(get: { folder.theme }, set: {
                        folder.theme = $0
                        folder.customColor = nil
                    })) {
                        Text("Follow App").tag(String?.none)
                        ForEach(arrangement.themes, id: \.selection.id) { stop in
                            Label { Text(verbatim: stop.title) } icon: {
                                Image(systemName: "circle.fill").foregroundStyle(stop.color)
                            }.tag(Optional(stop.selection.id))
                        }
                    }
                    ColorPicker("Custom Color", selection: Binding(get: { color }, set: {
                        folder.customColor = SavedPaletteColor(color: $0)
                    }), supportsOpacity: false)
                    if folder.customColor != nil {
                        Button("Use Theme Color") { folder.customColor = nil }
                    }
                    LabeledContent("Transparency", value: transparency.wrappedValue, format: .percent.precision(.fractionLength(0)))
                    Slider(value: transparency, in: 0...1, step: 0.01) { Text("Transparency") }
                }
                artworkSection
                if !creating {
                    Section {
                        Button("Dissolve Folder", role: .destructive) { commit(nil, nil); dismiss() }
                    } footer: {
                        Text("Returns games to the library. No game files are moved or deleted.")
                    }
                }
            }
            .scrollContentBackground(.hidden)
            .scrollDismissesKeyboard(.interactively)
            .background(Color.clear)
            .navigationTitle(creating ? "Add Folder" : "Customize Folder")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) { Button("Cancel") { dismiss() } }
                ToolbarItem(placement: .confirmationAction) {
                    Button(creating ? "Select Games" : "Save", action: save)
                        .disabled(loading || folder.name.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty)
                }
            }
        }
        .background(Color.clear)
        .glassSurface(clear: false, cornerRadius: 26)
        .onAppear { arrangement.prepareThemes() }
        .task(id: picker) { await loadImage() }
    }

    private var preview: ImportLayout.Folder {
        var copy = folder
        if copy.name.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty { copy.name = "New Folder" }
        return copy
    }

    private var icons: some View {
        LazyVGrid(columns: [GridItem(.adaptive(minimum: 44), spacing: 6)], spacing: 6) {
            ForEach(["folder.fill", "gamecontroller.fill", "star.fill", "bolt.fill", "heart.fill",
                     "flag.checkered", "moon.stars.fill", "trophy.fill", "flame.fill", "car.fill"],
                    id: \.self) { symbol in
                let selected = symbol == (folder.symbol ?? "folder.fill")
                Button {
                    folder.symbol = symbol == "folder.fill" ? nil : symbol
                } label: {
                    Image(systemName: symbol)
                        .font(.title3)
                        .frame(width: 44, height: 44)
                        .foregroundStyle(selected ? color : .primary)
                        .background(color.opacity(selected ? 0.20 : 0), in: Circle())
                        .overlay { Circle().strokeBorder(color.opacity(selected ? 0.8 : 0), lineWidth: 1.5) }
                        .contentShape(Circle())
                }
                .buttonStyle(.plain)
                .accessibilityAddTraits(selected ? .isSelected : [])
            }
        }
    }

    private var artworkSection: some View {
        Section("Cover Image") {
            PhotosPicker(selection: $picker, matching: .images) {
                Label("Choose Photo", systemImage: "photo")
            }
            if loading { ProgressView() }
            if failed { Text("Couldn’t save the image. Choose another photo.").foregroundStyle(.red) }
            Menu {
                Button("Automatic Stack") { setCover(nil) }
                ForEach(games) { game in
                    Button(game.displayName) { setCover(game.importKey) }
                }
            } label: {
                LabeledContent("Game Cover", value: draftImage != nil || folder.artwork != nil ? "Photo" :
                    games.first { $0.importKey == folder.coverGame }?.displayName ?? "Automatic Stack")
                    .lineLimit(1)
            }
        }
    }

    private func setCover(_ key: String?) {
        picker = nil
        loading = false
        draftData = nil
        draftImage = nil
        folder.artwork = nil
        folder.coverGame = key
        failed = false
    }

    private func loadImage() async {
        guard let picker else { return }
        loading = true
        failed = false
        defer { if !Task.isCancelled { loading = false } }
        do {
            guard let data = try await picker.loadTransferable(type: Data.self) else { throw CocoaError(.fileReadCorruptFile) }
            let jpeg = try await FolderArtwork.makeThumbnail(data)
            try Task.checkCancellation()
            draftData = jpeg
            draftImage = UIImage(data: jpeg)
        } catch {
            if !Task.isCancelled { failed = true }
        }
    }

    private func save() {
        if !creating, let draftData {
            do { folder.artwork = try FolderArtwork.store(draftData); folder.coverGame = nil }
            catch { failed = true; return }
        }
        folder.name = String(folder.name.trimmingCharacters(in: .whitespacesAndNewlines).prefix(60))
        commit(folder, draftData)
        dismiss()
    }
}

#Preview("Folder • stacked covers") {
    let games = ["Night Drive", "Eclipse", "Velocity"].map {
        ISOEntry(name: $0 + ".iso", fileURL: nil, bootPath: nil, coverURL: nil, coverSignature: nil,
                 metadata: [:], size: 0, isFavorite: false)
    }
    let folder = ImportLayout.Folder(name: "Classics", members: games.map(\.importKey))
    FolderFace(folder: folder, games: games, color: .indigo, height: 248, row: false)
        .frame(width: 180).padding().preferredColorScheme(.dark)
}

struct FolderThemeOption {
    let selection: AppearanceThemeSelection
    let title: String
    let color: Color

    @MainActor static func spectrum() -> [Self] {
        let gallery = ThemeGalleryStore.shared
        let fallback = SettingsStore.shared.appearance.controllerNavigationAccentColor
        let stops = gallery.orderedSelections.map { selection -> (stop: Self, key: CGFloat) in
            let snapshot: AppearanceThemeSnapshot?
            var color = fallback
            switch selection {
            case .saved(let id):
                snapshot = gallery.themes.first { $0.id == id }?.snapshot
            case .preset(.custom):
                snapshot = gallery.customDraft
            case .preset(let preset):
                snapshot = gallery.bundledSnapshot(for: preset)
                color = preset.configuration?.accentPalette.semanticAccentColor ?? fallback
            }
            if let snapshot {
                color = snapshot.controllerNavigationCustomAccentColor?.color
                    ?? snapshot.controllerNavigationAccentPalette.semanticAccentColor
            }
            var hue: CGFloat = 0, saturation: CGFloat = 0, brightness: CGFloat = 0
            UIColor(color).getHue(&hue, saturation: &saturation, brightness: &brightness, alpha: nil)
            // Neutrals don't have a meaningful hue. Group them from dark to light.
            let key = saturation < 0.1 ? 1 + brightness : hue
            return (Self(selection: selection, title: gallery.title(for: selection), color: color), key)
        }
        return stops.sorted { $0.key < $1.key }.map(\.stop)
    }
}


struct LibraryPressStyle: ButtonStyle {
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    func makeBody(configuration: Configuration) -> some View {
        configuration.label
            .scaleEffect(configuration.isPressed && !reduceMotion ? 0.96 : 1)
            .opacity(configuration.isPressed ? 0.78 : 1)
            .animation(reduceMotion ? nil : .snappy(duration: 0.22), value: configuration.isPressed)
    }
}

