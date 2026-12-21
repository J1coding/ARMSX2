// SPDX-License-Identifier: GPL-3.0+
import Foundation

enum SaveSource: String, CaseIterable, Identifiable, Sendable {
    case apollo = "Apollo Saves"
    case pro = "MemCard Pro2 · dyreschlock"
    case folders = "PS2 Saves · AlwinGarside"
    var id: String { rawValue }

    var project: String {
        switch self {
        case .apollo: "bucanero/apollo-saves"
        case .pro: "dyreschlock/ps2-opl-loadout"
        case .folders: "AlwinGarside/PS2"
        }
    }

    var website: URL {
        if self == .apollo { return URL(string: "https://bucanero.github.io/apollo-saves/PS2/")! }
        return URL(string: "https://github.com/" + project)!
    }
}

struct CommunitySave: Identifiable, Sendable {
    let source: SaveSource
    let title: String
    let paths: [String]
    var id: String { source.project + "/" + paths[0] }
}

enum SaveFailure: LocalizedError {
    case invalid, unavailable, tooLarge, mismatch, duplicate
    var errorDescription: String? {
        switch self {
        case .invalid: "This isn’t a supported PS2 save or its contents are damaged."
        case .unavailable: "The save source is unavailable. Try again later."
        case .tooLarge: "This download exceeds the size limit."
        case .mismatch: "This save does not match the selected game’s disc serial."
        case .duplicate: "An identical save is already in Downloads."
        }
    }
}

actor PS2SaveCatalog {
    static let shared = PS2SaveCatalog()
    private struct Tree: Decodable {
        struct Entry: Decodable { let type: String; let path: String; let size: Int? }
        let truncated: Bool
        let tree: [Entry]
    }
    private var trees: [SaveSource: (Date, [Tree.Entry])] = [:]
    private var cachedSaves: [String: (Date, [CommunitySave])] = [:]
    private var treeRequests: [SaveSource: Task<[Tree.Entry], Error>] = [:]
    private var pending: [String: Task<[CommunitySave], Error>] = [:]
    private var failedTrees: [SaveSource: Date] = [:]
    private let session: URLSession = {
        let configuration = URLSessionConfiguration.ephemeral
        configuration.timeoutIntervalForRequest = 18
        configuration.httpMaximumConnectionsPerHost = 3
        configuration.timeoutIntervalForResource = 60
        return URLSession(configuration: configuration)
    }()

    static func serial(_ text: String) -> String {
        let value = text.uppercased().filter { $0.isASCII && ($0.isLetter || $0.isNumber) }
        guard value.count == 9, value.prefix(4).allSatisfy(\.isLetter), value.suffix(5).allSatisfy(\.isNumber) else { return "" }
        return String(value.prefix(4)) + "-" + value.suffix(5)
    }

    private func get(_ url: URL, limit: Int, allowMissing: Bool = false, progress: Progress? = nil) async throws -> Data {
        var request = URLRequest(url: url)
        request.setValue("ARMSX2-iOS", forHTTPHeaderField: "User-Agent")
        let (bytes, response) = try await session.bytes(for: request)
        defer { bytes.task.cancel() }
        guard let http = response as? HTTPURLResponse, http.url?.scheme == "https",
              http.url?.host == url.host else { throw SaveFailure.unavailable }
        if allowMissing && http.statusCode == 404 { return Data() }
        guard http.statusCode == 200 else { throw SaveFailure.unavailable }
        guard http.expectedContentLength <= limit else { throw SaveFailure.tooLarge }
        progress?.totalUnitCount = max(1, http.expectedContentLength)
        var data = Data()
        data.reserveCapacity(max(0, Int(http.expectedContentLength)))
        for try await byte in bytes {
            guard data.count < limit else { throw SaveFailure.tooLarge }
            if data.count.isMultiple(of: 16384) {
                try Task.checkCancellation()
                if http.expectedContentLength > 0 { progress?.completedUnitCount = Int64(data.count) }
            }
            data.append(byte)
        }
        if let progress { progress.completedUnitCount = progress.totalUnitCount }
        return data
    }

    func search(_ source: SaveSource, serial: String, refresh: Bool) async throws -> [CommunitySave] {
        guard !serial.isEmpty, Self.serial(serial) == serial else { throw SaveFailure.mismatch }
        let key = source.project + ":" + serial
        if let request = pending[key] { return try await request.value }
        if !refresh, let (date, rows) = cachedSaves[key], Date().timeIntervalSince(date) < 600 { return rows }
        let request = Task { try await lookup(source, serial: serial, refresh: refresh) }
        pending[key] = request
        defer { pending[key] = nil }
        let rows = try await request.value
        if cachedSaves.count >= 256 { cachedSaves.removeAll(keepingCapacity: true) }
        cachedSaves[key] = (Date(), rows)
        return rows
    }

    // A repository tree contains every game. Concurrent cover lookups share
    // one request, including the cold launch before any tree has been cached.
    private func tree(_ source: SaveSource, refresh: Bool) async throws -> [Tree.Entry] {
        if let task = treeRequests[source] { return try await task.value }
        if !refresh, let (date, entries) = trees[source], Date().timeIntervalSince(date) < 3600 { return entries }
        if !refresh, let failure = failedTrees[source], Date().timeIntervalSince(failure) < 60 {
            throw SaveFailure.unavailable
        }
        let task = Task { () throws -> [Tree.Entry] in
            let url = URL(string: "https://api.github.com/repos/\(source.project)/git/trees/HEAD?recursive=1")!
            let data = try await get(url, limit: 5 * 1024 * 1024)
            let index = try JSONDecoder().decode(Tree.self, from: data)
            guard !index.truncated else { throw SaveFailure.unavailable }
            return index.tree.filter { $0.type == "blob" && ($0.size ?? Int.max) <= 8388608 }
        }
        treeRequests[source] = task
        defer { treeRequests[source] = nil }
        do {
            let entries = try await task.value
            trees[source] = (Date(), entries)
            failedTrees[source] = nil
            return entries
        } catch {
            failedTrees[source] = Date()
            throw error
        }
    }

    private func lookup(_ source: SaveSource, serial: String, refresh: Bool) async throws -> [CommunitySave] {
        if source == .apollo {
            let disc = serial.replacingOccurrences(of: "-", with: "")
            let url = source.website.appendingPathComponent(disc + "/saves.txt")
            let data = try await get(url, limit: 512 * 1024, allowMissing: true)
            var seen = Set<String>()
            return String(decoding: data, as: UTF8.self).split(whereSeparator: \.isNewline).compactMap { line in
                let fields = line.split(separator: "=", maxSplits: 1)
                guard fields.count == 2, fields[0].hasSuffix(".zip"), fields[0].count == 12,
                      fields[0].prefix(8).allSatisfy(\.isHexDigit), seen.insert(String(fields[0])).inserted else { return nil }
                return CommunitySave(source: source, title: String(fields[1].prefix(190)), paths: [disc + "/" + fields[0]])
            }
        }

        let entries = try await tree(source, refresh: refresh)
        if source == .pro {
            return entries.compactMap { file in
                guard file.size == 8388608, file.path.hasPrefix("mcp2/PS2/\(serial)/\(serial)-"),
                      file.path.hasSuffix(".mc2"), file.path.split(separator: "/").count == 4 else { return nil }
                return CommunitySave(source: source, title: (file.path as NSString).lastPathComponent, paths: [file.path])
            }
        }
        var folders: [String: [String]] = [:]
        for entry in entries {
            let parts = entry.path.components(separatedBy: "/")
            guard parts.count == 4, parts[0] == "mc", ["0","1"].contains(parts[1]),
                  parts[2].hasPrefix("B"), parts[2].dropFirst(2).hasPrefix(serial),
                  PS2SaveStorage.validName(parts[2]), PS2SaveStorage.validName(parts[3]) else { continue }
            folders[parts.dropLast().joined(separator: "/"), default: []].append(entry.path)
        }
        return folders.keys.sorted().compactMap { folder in
            guard let paths = folders[folder], paths.count <= 64,
                  paths.contains(where: { $0.lowercased().hasSuffix("/icon.sys") }) else { return nil }
            return CommunitySave(source: source, title: (folder as NSString).lastPathComponent, paths: paths)
        }
    }

    func download(_ entry: CommunitySave, serial: String, progress: Progress? = nil) async throws -> URL {
        let root = entry.source == .apollo ? entry.source.website :
            URL(string: "https://raw.githubusercontent.com/\(entry.source.project)/HEAD/")!
        var budget = 9 * 1024 * 1024
        var files: [String: Data] = [:]
        progress?.totalUnitCount = Int64(entry.paths.count + 1)
        for path in entry.paths {
            try Task.checkCancellation()
            let part = progress.map { parent in
                let child = Progress(totalUnitCount: 1)
                parent.addChild(child, withPendingUnitCount: 1)
                return child
            }
            let data = try await get(root.appendingPathComponent(path), limit: budget, progress: part)
            budget -= data.count
            files[(path as NSString).lastPathComponent] = data
        }
        try Task.checkCancellation()
        let file: Data
        let ext: String
        if entry.source == .folders {
            let parent = (entry.paths[0] as NSString).deletingLastPathComponent
            file = try PS2SaveStorage.makePSU(directory: (parent as NSString).lastPathComponent, files: files)
            ext = "psu"
        } else {
            guard let data = files.values.first else { throw SaveFailure.invalid }
            file = data
            ext = entry.source == .pro ? "mc2" : "zip"
        }
        return try await PS2SaveStorage.shared.store(file, ext: ext, title: entry.title, serial: serial)
    }
}
