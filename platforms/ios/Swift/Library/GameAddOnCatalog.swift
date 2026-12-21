// SPDX-License-Identifier: GPL-3.0+

import CryptoKit
import Foundation
import Observation

/// A disc revision, not a cover filename or library position. Multiple images
/// of the same disc share a lookup, but distinct revisions keep their own CRCs.
struct CatalogDisc: Hashable, Sendable {
    let serial: String
    let crc: String

    @MainActor init(_ game: ISOEntry) {
        serial = PadLayoutGameIdentity.normalizedSerial(game.metadata[.serial])
        crc = PatchStore.formattedCRC(game.metadata[.crc])
    }

    var textureSerial: String? { TextureCatalog.normalizedSerial(serial) }
}

struct CatalogPatchFile: Sendable {
    let url: URL
    let source: String
    let cheat: Bool

    struct Entry: Identifiable, Sendable {
        let name: String
        let summary: String
        let file: CatalogPatchFile
        let index: Int
        let fingerprint: SHA256.Digest
        var id: String { (file.cheat ? "cheat:" : "patch:") + name.lowercased() }

        /// A cache refresh must never silently change what the user selected.
        /// Slice on demand rather than retaining all downloaded code in the UI.
        func loadSelection() async throws -> String {
            let data = try Data(contentsOf: file.cacheLocation)
            guard SHA256.hash(data: data) == fingerprint,
                  let text = file.installText(data),
                  let block = PnachParser.blocks(text).first(where: { $0.draftIndex == index }),
                  block.hasPatch, !block.isLegacy, block.name == name else { throw CocoaError(.fileReadCorruptFile) }
            let lines = text.replacingOccurrences(of: "\r\n", with: "\n")
                .replacingOccurrences(of: "\r", with: "\n").components(separatedBy: "\n")
            return lines[block.startLine..<block.endLine].joined(separator: "\n")
        }

        var symbol: String {
            let value = name.lowercased()
            if value.contains("wide") || value.contains("16:9") { return "rectangle.expand.vertical" }
            if value.contains("interlac") || value.contains("progressive") { return "line.3.horizontal" }
            if value.contains("fps") || value.contains("speed") { return "speedometer" }
            if value.contains("magic") || value.contains("mana") || value.contains(" mp") { return "sparkles" }
            if value.contains("money") || value.contains("cash") || value.contains("gold") { return "dollarsign.circle" }
            if value.contains("health") || value.contains(" hp") || value.contains("life") { return "heart.fill" }
            if value.contains("unlock") { return "lock.open.fill" }
            if value.contains("infinite") || value.contains("unlimited") { return "infinity" }
            return file.cheat ? "bolt.fill" : "wrench.and.screwdriver"
        }
    }

    struct Result: Sendable {
        let file: CatalogPatchFile
        let entries: [Entry]
        let stale: Bool
    }

    private var cacheLocation: URL {
        let key = SHA256.hash(data: Data(url.absoluteString.utf8)).map { String(format: "%02x", $0) }.joined()
        return URL.cachesDirectory.appending(path: "GameAddOns/\(key).data")
    }

    /// Keep the download outside the core's PNACH search paths. Headerless
    /// commands would be active immediately in those folders.
    func installText(_ data: Data) -> String? {
        guard data.count <= PatchStore.maxPatchDownloadBytes,
              let raw = String(data: data, encoding: .utf8) ?? String(data: data, encoding: .ascii) else { return nil }
        return PnachParser.wrappingLegacyPatches(raw, header: source)
    }

    private func decode(_ data: Data, stale: Bool) -> Result? {
        guard let text = installText(data), case .valid(let parsed) = PnachParser.parse(text) else { return nil }
        let fingerprint = SHA256.hash(data: data)
        let entries = parsed.enumerated().compactMap { index, item -> Entry? in
            guard !item.isLegacy else { return nil }
            return Entry(name: item.name, summary: item.summary, file: self, index: index, fingerprint: fingerprint)
        }
        return Result(file: self, entries: entries, stale: stale)
    }

    func fetch() async -> Result {
        let location = cacheLocation
        guard !Task.isCancelled else { return Result(file: self, entries: [], stale: true) }
        let old = try? Data(contentsOf: location)
        let date = try? location.resourceValues(forKeys: [.contentModificationDateKey]).contentModificationDate
        let empty = Result(file: self, entries: [], stale: false)
        if let old, let date, Date().timeIntervalSince(date) < 6 * 3600 {
            if old.isEmpty { return empty } // Cached 404.
            if let match = decode(old, stale: false) { return match }
        }
        do {
            var request = URLRequest(url: url)
            request.timeoutInterval = 12
            let (data, response) = try await URLSession.shared.data(for: request)
            try Task.checkCancellation()
            let code = (response as? HTTPURLResponse)?.statusCode
            let result: Result
            if code == 404 {
                result = empty
            } else if code == 200, let match = decode(data, stale: false) {
                result = match
            } else {
                throw URLError(.cannotParseResponse)
            }
            try FileManager.default.createDirectory(at: location.deletingLastPathComponent(), withIntermediateDirectories: true)
            try (code == 404 ? Data() : data).write(to: location, options: .atomic)
            return result
        } catch {
            if !Task.isCancelled, let old, let previous = decode(old, stale: true) { return previous }
            return Result(file: self, entries: [], stale: true)
        }
    }
}

struct CatalogPatchMatches: Sendable {
    var files: [CatalogPatchFile.Result] = []
    var cheats: [CatalogPatchFile.Entry] = []
    var patches: [CatalogPatchFile.Entry] = []
    var count: Int { cheats.count + patches.count }
    var stale: Bool { files.contains(where: \.stale) }

    static func fetch(_ sources: [CatalogPatchFile]) async -> Self {
        var matches = Self()
        var seen = Set<String>()
        for source in sources {
            guard !Task.isCancelled else { break }
            let result = await source.fetch()
            matches.files.append(result)
            for entry in result.entries where seen.insert(entry.id).inserted {
                if source.cheat { matches.cheats.append(entry) } else { matches.patches.append(entry) }
            }
        }
        return matches
    }
}

@MainActor @Observable
final class GameAddOnCatalog {
    private(set) var saveCounts: [String: String] = [:]

    func checkSaves(for serial: String) async {
        guard !serial.isEmpty, saveCounts[serial] == nil else { return }
        do { try await Task.sleep(for: .milliseconds(165)) } catch { return }
        var count = 0
        var incomplete = false
        for source in SaveSource.allCases {
            guard !Task.isCancelled else { return }
            do {
                count += try await PS2SaveCatalog.shared.search(source, serial: serial, refresh: false).count
            } catch { incomplete = true }
        }
        guard !Task.isCancelled else { return }
        saveCounts[serial] = incomplete && count == 0 ? "–" : count.formatted()
    }

    func updateSaveCount(_ count: Int, serial: String, incomplete: Bool) {
        saveCounts[serial] = incomplete && count == 0 ? "–" : count.formatted()
    }

    private(set) var results: [CatalogDisc: CatalogPatchMatches] = [:]
    private(set) var packs: [String: [TextureCatalogPack]] = [:]
    private(set) var catalogReady = false
    private(set) var catalogStale = false
    private(set) var scanning = false
    var retry = 0
    @ObservationIgnored private var lastKey: ScanKey?
    @ObservationIgnored private var indexedSerials: Set<String>?
    @ObservationIgnored private var generation = 0

    struct ScanKey: Equatable {
        let discs: [CatalogDisc: String]
        let retry: Int
    }

    var incomplete: Bool { catalogStale || results.values.contains(where: \.stale) }

    func scan(_ key: ScanKey) async {
        guard !Task.isCancelled else { return }
        if lastKey?.retry != key.retry { saveCounts.removeAll() }
        generation += 1
        let run = generation
        defer { if run == generation { scanning = false } }
        let discs = key.discs
        if lastKey != key {
            let previous = lastKey
            let retrying = previous?.retry != key.retry
            results = results.filter { disc, matches in
                discs[disc] != nil && discs[disc] == previous?.discs[disc] && !(retrying && matches.stale)
            }
            if retrying { indexedSerials = nil }
            lastKey = key
        }
        guard !discs.isEmpty else {
            packs.removeAll()
            indexedSerials = nil
            catalogReady = false
            catalogStale = false
            return
        }
        let serials = Set(discs.keys.compactMap(\.textureSerial))
        let pending = discs.filter { results[$0.key] == nil }
        guard !pending.isEmpty || serials != indexedSerials else { return }
        scanning = true
        async let textures: Void = indexTextures(serials)
        await withTaskGroup(of: (CatalogDisc, CatalogPatchMatches).self) { group in
            var queue = pending.makeIterator()
            @MainActor func submitNext() {
                guard !Task.isCancelled, let (disc, title) = queue.next() else { return }
                let files = sources(disc: disc, title: title)
                group.addTask(priority: .utility) {
                    (disc, await CatalogPatchMatches.fetch(files))
                }
            }
            for _ in 0..<2 { submitNext() }
            for await (disc, matches) in group {
                guard !Task.isCancelled, run == generation else { return }
                results[disc] = matches
                submitNext()
            }
        }
        await textures
    }

    private func sources(disc: CatalogDisc, title: String) -> [CatalogPatchFile] {
        guard !disc.crc.isEmpty else { return [] }
        let store = PatchStore.shared
        var files: [CatalogPatchFile] = []
        for cheat in [false, true] {
            let templates = cheat ? store.cheatDatabaseURLTemplates : store.patchDatabaseURLTemplates
            for template in templates {
                guard let url = store.resolvedDatabaseURL(template: template, serial: disc.serial,
                                                          crc: disc.crc, title: title),
                      !files.contains(where: { $0.url == url && $0.cheat == cheat }) else { continue }
                files.append(CatalogPatchFile(url: url, source: PatchSource.databaseName(forTemplate: template),
                                              cheat: cheat))
            }
        }
        return files
    }

    private func indexTextures(_ serials: Set<String>) async {
        guard !Task.isCancelled, indexedSerials != serials else { return }
        let run = generation
        indexedSerials = nil
        catalogReady = false
        catalogStale = false
        guard !serials.isEmpty else {
            packs.removeAll()
            indexedSerials = serials
            catalogReady = true
            return
        }
        let catalog = await TextureCatalog.load()
        guard !Task.isCancelled, run == generation else { return }
        indexedSerials = serials
        var index: [String: [TextureCatalogPack]] = [:]
        for pack in catalog?.packs ?? [] {
            for serial in Set(pack.serials) where serials.contains(serial) {
                index[serial, default: []].append(pack)
            }
        }
        packs = index.mapValues { TextureCatalog.sorted($0, by: .game) }
        catalogStale = catalog?.stale ?? true
        catalogReady = catalog != nil
    }
}
