// LibraryArrangement.swift — The library page on screen, and arranging it by dragging
// SPDX-License-Identifier: GPL-3.0+

import SwiftUI
import UniformTypeIdentifiers

enum LibraryItem: Identifiable, Equatable {
    case game(ISOEntry)
    case folder(LibraryLayout.Folder, [ISOEntry])

    var id: String {
        switch self {
        case .game(let game): game.id
        case .folder(let folder, _): folder.id
        }
    }

    var game: ISOEntry? {
        if case .game(let game) = self { game } else { nil }
    }

    /// What the layout stores. A local game's id is a path that changes with every app update.
    var key: String { game?.libraryKey ?? id }
}

extension ISOEntry {
    var libraryKey: String { (isExternal ? "external:" : "local:") + bootName }
}

enum LibraryFolderPhotos {
    private static let directory = URL.applicationSupportDirectory.appending(path: "LibraryFolderCovers")

    static func url(_ id: UUID) -> URL {
        directory.appending(path: "\(id.uuidString).jpg")
    }

    static func save(_ jpeg: Data) throws -> UUID {
        let id = UUID()
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        try jpeg.write(to: url(id), options: .atomic)
        return id
    }

    static func removeAll(except kept: Set<UUID>) {
        let kept = Set(kept.map { url($0).lastPathComponent })
        for name in (try? FileManager.default.contentsOfDirectory(atPath: directory.path)) ?? [] where !kept.contains(name) {
            try? FileManager.default.removeItem(at: directory.appending(path: name))
        }
    }
}

@MainActor
@Observable
final class LibraryArrangement {
    private static let layoutKey = "ARMSX2iOSLibraryLayout"

    private(set) var layout: LibraryLayout
    private(set) var items: [LibraryItem] = []
    private(set) var openFolderID: String?
    private(set) var isEditing = false
    /// The folder in the style panel, and the new folder whose games are being ticked.
    var styledFolder: LibraryLayout.Folder?
    var newFolder: LibraryLayout.Folder?

    @ObservationIgnored private(set) var lifted: String?
    /// The lifted item while it is over the library.
    private(set) var dragged: String?
    /// The tile that takes the dragged game in when it is dropped now.
    private(set) var groupTarget: String?
    @ObservationIgnored private var hovered: String?
    @ObservationIgnored private var hoverTask: Task<Void, Never>?
    @ObservationIgnored private var leaveTask: Task<Void, Never>?
    @ObservationIgnored private var preview: LibraryLayout?

    @ObservationIgnored private(set) var games: [String: ISOEntry] = [:]
    @ObservationIgnored private var gameKeys: [String] = []
    @ObservationIgnored private var undoSteps: [LibraryLayout] = []
    @ObservationIgnored private var redoSteps: [LibraryLayout] = []
    private(set) var canUndo = false
    private(set) var canRedo = false

    init() {
        let stored = UserDefaults.standard.data(forKey: Self.layoutKey)
            .flatMap { try? JSONDecoder().decode(LibraryLayout.self, from: $0) }
        layout = stored ?? LibraryLayout()
        if stored != nil { LibraryFolderPhotos.removeAll(except: Set(layout.folders.compactMap(\.photo))) }
    }

    var openFolder: LibraryLayout.Folder? { layout.folders.first { $0.id == openFolderID } }
    var sortsByName: Bool { layout.order == nil && openFolderID == nil }
    var hasLooseGames: Bool {
        let filed = Set(layout.folders.flatMap(\.members))
        return gameKeys.contains { !filed.contains($0) }
    }

    func title(of key: String) -> String {
        games[key]?.displayName ?? layout.folders.first { $0.id == key }?.name ?? ""
    }

    func update(_ entries: [ISOEntry]) {
        games = Dictionary(entries.map { ($0.libraryKey, $0) }, uniquingKeysWith: { first, _ in first })
        gameKeys = entries.map(\.libraryKey)
        rebuild()
    }

    func open(_ folder: String?) {
        openFolderID = folder
        rebuild()
    }

    private func rebuild() {
        let layout = preview ?? layout
        if openFolderID != nil, layout.keys(in: openFolderID, games: gameKeys).isEmpty { openFolderID = nil }
        let updated: [LibraryItem] = layout.keys(in: openFolderID, games: gameKeys).compactMap { key in
            if let game = games[key] { return .game(game) }
            guard let folder = layout.folders.first(where: { $0.id == key }) else { return nil }
            let members = folder.members.compactMap { games[$0] }
            return members.isEmpty ? nil : .folder(folder, members)
        }
        if updated != items { items = updated }
    }

    private func change(_ next: LibraryLayout) {
        if next != layout, isEditing {
            undoSteps.append(layout)
            redoSteps.removeAll()
        }
        show(next)
    }

    private func show(_ next: LibraryLayout) {
        layout = next
        preview = nil
        canUndo = !undoSteps.isEmpty
        canRedo = !redoSteps.isEmpty
        UserDefaults.standard.set(try? JSONEncoder().encode(layout), forKey: Self.layoutKey)
        withAnimation(Self.animation) { rebuild() }
    }

    static var animation: Animation? {
        UIAccessibility.isReduceMotionEnabled ? nil : .snappy(duration: 0.28)
    }

    // MARK: Folders

    func createNewFolder() {
        guard var folder = newFolder else { return }
        folder.members = gameKeys.filter(folder.members.contains)
        newFolder = nil
        var next = layout
        next.insert(folder)
        change(next)
    }

    func saveStyle(of folder: LibraryLayout.Folder) {
        guard let index = layout.folders.firstIndex(where: { $0.id == folder.id }) else { return }
        var next = layout
        next.folders[index] = folder
        change(next)
    }

    func dissolve(_ folder: String) {
        var next = layout
        next.dissolve(folder)
        change(next)
    }

    func takeOut(_ game: String) {
        guard let folder = openFolderID else { return }
        var next = layout
        next.release(game, from: folder)
        change(next)
    }

    func group(_ game: String, with target: String) {
        var next = layout
        let created = next.group(game, with: target, name: SettingsStore.shared.localized("New Folder"), games: gameKeys)
        change(next)
        styledFolder = created
    }

    func move(_ key: String, beside target: String, after: Bool) {
        var next = layout
        next.move(key, beside: target, after: after, in: openFolderID, games: gameKeys)
        change(next)
    }

    // MARK: Editing

    func beginEditing() {
        undoSteps.removeAll()
        redoSteps.removeAll()
        show(layout)
        isEditing = true
    }

    func endEditing(keepingChanges: Bool) {
        lifted = nil
        endDrag()
        isEditing = false
        if !keepingChanges, let first = undoSteps.first { show(first) }
    }

    func undo() {
        guard let last = undoSteps.popLast() else { return }
        redoSteps.append(layout)
        show(last)
    }

    func redo() {
        guard let next = redoSteps.popLast() else { return }
        undoSteps.append(layout)
        show(next)
    }

    // MARK: Dragging

    /// Nothing shows until the drag is over the library: a hold can end without one, and the system does not tell.
    func beginDrag(_ key: String) -> NSItemProvider {
        lifted = key
        let provider = NSItemProvider()
        provider.registerDataRepresentation(forTypeIdentifier: UTType.data.identifier, visibility: .ownProcess) { reply in
            reply(Data(), nil)
            return nil
        }
        return provider
    }

    func dragEntered() {
        leaveTask?.cancel()
        if dragged != lifted { dragged = lifted }
    }

    /// On the way from one drop target to the next the drag is over neither for a moment.
    func dragExited() {
        stopHovering()
        leaveTask?.cancel()
        leaveTask = Task { [weak self] in
            try? await Task.sleep(for: .milliseconds(200))
            if !Task.isCancelled { self?.endDrag() }
        }
    }

    func hover(over target: String, middle: Bool, after: Bool) {
        guard let dragged, dragged != target else { return }
        guard middle, openFolderID == nil, games[dragged] != nil else {
            stopHovering()
            var next = layout
            next.move(dragged, beside: target, after: after, in: openFolderID, games: gameKeys)
            guard next != preview else { return }
            preview = next
            withAnimation(Self.animation) { rebuild() }
            return
        }
        guard hovered != target else { return }
        stopHovering()
        hovered = target
        hoverTask = Task { [weak self] in
            try? await Task.sleep(for: .milliseconds(450))
            if !Task.isCancelled { self?.groupTarget = target }
        }
    }

    private func stopHovering() {
        hoverTask?.cancel()
        hovered = nil
        groupTarget = nil
    }

    func drop(outOfFolder: Bool = false) -> Bool {
        guard let dragged else { return false }
        if outOfFolder {
            takeOut(dragged)
        } else if let groupTarget {
            group(dragged, with: groupTarget)
        } else if let preview {
            change(preview)
        }
        lifted = nil
        endDrag()
        return true
    }

    private func endDrag() {
        leaveTask?.cancel()
        stopHovering()
        dragged = nil
        guard preview != nil else { return }
        preview = nil
        withAnimation(Self.animation) { rebuild() }
    }
}
