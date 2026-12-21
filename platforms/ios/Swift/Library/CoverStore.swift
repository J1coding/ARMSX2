// CoverStore.swift - Local game cover lookup/import for the iOS game library
// SPDX-License-Identifier: GPL-3.0+

import Foundation
import ImageIO
import PhotosUI
import SwiftUI
import UniformTypeIdentifiers
import WebKit

struct CoverGameInfo: Sendable {
    let name: String
    let fileURL: URL?
    let metadata: [ARMSX2GameLibraryKey: String]
    let hasCover: Bool
}

/// Immutable filename index used by one Game Library refresh. Each cover
/// directory is enumerated once, regardless of the number of games.
struct CoverLibraryLookupIndex {
    fileprivate let managedDirectories: [URL]
    fileprivate let fallbackDirectories: [URL]
    fileprivate let filesByDirectory: [String: [String: URL]]
}

struct CoverDownloadSummary: Sendable {
    let downloaded: Int
    var missing: [CoverGameInfo] = []
}

struct CoverReviewBatch: Identifiable {
    let id = UUID()
    let games: [CoverGameInfo]
    var replacesCover = false
}

@MainActor
@Observable
final class CoverStore {
    static let shared = CoverStore()

    static let defaultCoverURLTemplate = "https://raw.githubusercontent.com/xlenore/ps2-covers/main/covers/default/${serial}.jpg"

    static let imageExtensions: [String] = ["jpg", "jpeg", "png", "webp", "heic", "heif"]
    static let coverContentTypes: [UTType] = {
        var types: [UTType] = [.item, .data, .content, .image]
        for ext in imageExtensions {
            if let type = UTType(filenameExtension: ext), !types.contains(type) {
                types.append(type)
            }
        }
        return types
    }()

    private let fileManager = FileManager.default

    var lastCoverMessage: String?
    var showCoverAlert = false
    var review: CoverReviewBatch?
    var coverURLTemplate: String {
        get {
            let stored = UserDefaults.standard.string(forKey: "ARMSX2iOSCoverURLTemplate")
            return stored?.isEmpty == false ? stored! : Self.defaultCoverURLTemplate
        }
        set {
            UserDefaults.standard.set(newValue.trimmingCharacters(in: .whitespacesAndNewlines), forKey: "ARMSX2iOSCoverURLTemplate")
        }
    }
    var isDownloadingCovers = false

    private init() {}

    /// True when the photo became the game's cover, so the caller reloads the library.
    func importCoverPhoto(_ photoItem: PhotosPickerItem, forGameNamed gameName: String) async -> Bool {
        do {
            guard let data = try await photoItem.loadTransferable(type: Data.self) else {
                lastCoverMessage = "The selected photo could not be loaded."
                showCoverAlert = true
                return false
            }
            importCoverData(data, forGameNamed: gameName)
            return true
        } catch {
            lastCoverMessage = "Cover import failed: \(error.localizedDescription)"
            showCoverAlert = true
            return false
        }
    }

    /// True when the library has games whose missing covers should download now.
    func saveCoverURLTemplate(_ draft: String, libraryIsEmpty: Bool) -> Bool {
        coverURLTemplate = draft
        guard libraryIsEmpty else { return true }
        lastCoverMessage = "Cover URL template saved."
        showCoverAlert = true
        return false
    }

    func resetCoverURLTemplate() {
        coverURLTemplate = Self.defaultCoverURLTemplate
        lastCoverMessage = "Cover URL template reset to the default."
        showCoverAlert = true
    }

    var primaryCoverDirectory: URL {
        let docs = URL.documentsDirectory
        let dir = docs.appendingPathComponent("armsx2_covers", isDirectory: true)
        try? fileManager.createDirectory(at: dir, withIntermediateDirectories: true)
        return dir
    }

    func coverURL(forGameName gameName: String, gamePath: URL?, metadata: [ARMSX2GameLibraryKey: String]) -> URL? {
        let candidates = coverBaseCandidates(forGameName: gameName, metadata: metadata)
        for dir in coverSearchDirectories(gamePath: gamePath) {
            if let url = findCover(in: dir, matching: candidates) {
                return url
            }
        }
        return nil
    }

    func makeLibraryCoverLookupIndex(gamePaths: [URL]) -> CoverLibraryLookupIndex {
        let managedDirectories = managedCoverDirectories()
        let docs = URL.documentsDirectory
        let iso = URL(fileURLWithPath: ARMSX2Bridge.isoDirectory(), isDirectory: true)
        let fallbackDirectories = uniqueURLs([iso, docs])
        let gameDirectories = gamePaths.map { $0.deletingLastPathComponent() }
        let directories = uniqueURLs(
            managedDirectories + gameDirectories + fallbackDirectories
        )

        var filesByDirectory: [String: [String: URL]] = [:]
        filesByDirectory.reserveCapacity(directories.count)
        for directory in directories {
            filesByDirectory[directory.standardizedFileURL.path] =
                coverFileLookup(in: directory)
        }

        return CoverLibraryLookupIndex(
            managedDirectories: managedDirectories,
            fallbackDirectories: fallbackDirectories,
            filesByDirectory: filesByDirectory
        )
    }

    func coverURL(
        forGameName gameName: String,
        gamePath: URL?,
        metadata: [ARMSX2GameLibraryKey: String],
        using index: CoverLibraryLookupIndex
    ) -> URL? {
        let candidates = coverBaseCandidates(
            forGameName: gameName,
            metadata: metadata
        )
        var directories = index.managedDirectories
        if let gamePath {
            directories.append(gamePath.deletingLastPathComponent())
        }
        directories.append(contentsOf: index.fallbackDirectories)

        for directory in uniqueURLs(directories) {
            let key = directory.standardizedFileURL.path
            guard let lookup = index.filesByDirectory[key] else { continue }
            if let url = findCover(in: lookup, matching: candidates) {
                return url
            }
        }
        return nil
    }

    func downloadMissingCovers(for games: [CoverGameInfo], showResult: Bool = true,
                               reviewMissing: Bool = false) async -> CoverDownloadSummary {
        let template = coverURLTemplate.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !template.isEmpty || reviewMissing else {
            if showResult {
                lastCoverMessage = "Set a cover URL template first."
                showCoverAlert = true
            } else {
                NSLog("[ARMSX2 iOS Covers] auto-download skipped: cover URL template is empty")
            }
            return CoverDownloadSummary(downloaded: 0)
        }

        guard !isDownloadingCovers else {
            if showResult {
                lastCoverMessage = "Cover download already in progress."
                showCoverAlert = true
            } else {
                NSLog("[ARMSX2 iOS Covers] auto-download skipped: cover download already in progress")
            }
            return CoverDownloadSummary(downloaded: 0)
        }

        isDownloadingCovers = true
        defer { isDownloadingCovers = false }

        var downloaded = 0
        var skipped = 0
        var missing: [CoverGameInfo] = []
        var attempted = Set<String>()

        for game in games {
            guard !Task.isCancelled else { break }
            if (!reviewMissing && game.hasCover) || coverURL(forGameName: game.name, gamePath: game.fileURL, metadata: game.metadata) != nil {
                skipped += 1
                continue
            }

            let candidates = buildCoverCandidateURLs(forGameName: game.name, metadata: game.metadata, template: template)
            var didDownload = false
            for url in candidates where attempted.insert(url.absoluteString).inserted {
                guard !Task.isCancelled else { break }
                if await downloadCover(from: url, forGameName: game.name, metadata: game.metadata) {
                    downloaded += 1
                    didDownload = true
                    break
                }
            }
            if !didDownload {
                missing.append(game)
            }
        }

        let failed = missing.count
        guard !Task.isCancelled else { return CoverDownloadSummary(downloaded: downloaded) }
        if reviewMissing && !missing.isEmpty {
            return CoverDownloadSummary(downloaded: downloaded, missing: missing)
        }
        if showResult {
            let summary = "Downloaded \(downloaded) cover(s). Skipped \(skipped) existing. Failed \(failed)."
            lastCoverMessage = failed > 0
                ? "\(summary)\nCheck your connection and Cover Source, or choose a local cover."
                : summary
            showCoverAlert = true
        } else {
            NSLog("[ARMSX2 iOS Covers] auto-download finished downloaded=%d skipped=%d failed=%d", downloaded, skipped, failed)
        }
        return CoverDownloadSummary(downloaded: downloaded)
    }

    @discardableResult
    func importCoverURLs(_ urls: [URL], forGameNamed gameName: String? = nil) -> String {
        var imported: [String] = []
        var rejected: [String] = []
        var failed: [String] = []

        if let gameName, urls.count == 1 {
            removeManagedCovers(forGameNamed: gameName)
        }

        for (index, sourceURL) in urls.enumerated() {
            let accessing = sourceURL.startAccessingSecurityScopedResource()
            defer { if accessing { sourceURL.stopAccessingSecurityScopedResource() } }

            let ext = normalizedImageExtension(for: sourceURL)
            guard Self.imageExtensions.contains(ext) else {
                rejected.append(sourceURL.lastPathComponent)
                continue
            }

            let baseName: String
            if let gameName, urls.count == 1 {
                baseName = preferredManagedCoverBaseName(forGameName: gameName)
            } else {
                let sourceBase = sourceURL.deletingPathExtension().lastPathComponent
                let fallback = sourceBase.isEmpty ? "cover_\(index + 1)" : sourceBase
                baseName = sanitizedCoverComponent(fallback)
            }

            let destination = primaryCoverDirectory.appendingPathComponent(baseName).appendingPathExtension(ext)
            do {
                try replaceCover(at: destination) {
                    try fileManager.copyItem(at: sourceURL, to: destination)
                }
                imported.append(sourceURL.lastPathComponent)
                NSLog("[ARMSX2 iOS Covers] imported %@ -> %@", sourceURL.lastPathComponent, destination.path)
            } catch {
                failed.append("\(sourceURL.lastPathComponent): \(error.localizedDescription)")
                NSLog("[ARMSX2 iOS Covers] import failed %@ -> %@ error=%@", sourceURL.lastPathComponent, destination.path, error.localizedDescription)
            }
        }

        var lines: [String] = []
        if !imported.isEmpty {
            let prefix = gameName == nil ? "Imported cover" : "Assigned cover"
            lines.append(imported.count == 1 ? "\(prefix): \(imported[0])" : "\(prefix)s: \(imported.count)")
        }
        if !rejected.isEmpty {
            lines.append("Unsupported image: \(rejected.joined(separator: ", "))")
        }
        if !failed.isEmpty {
            lines.append(failed.joined(separator: "\n"))
        }

        let message = lines.isEmpty ? "No covers imported." : lines.joined(separator: "\n")
        lastCoverMessage = message
        showCoverAlert = true
        return message
    }

    @discardableResult
    func importCoverData(_ data: Data, forGameNamed gameName: String) -> String {
        guard let ext = imageExtension(for: data) else {
            let message = "The selected photo is not a supported image."
            lastCoverMessage = message
            showCoverAlert = true
            return message
        }

        removeManagedCovers(forGameNamed: gameName)
        let baseName = preferredManagedCoverBaseName(forGameName: gameName)
        let destination = primaryCoverDirectory.appendingPathComponent(baseName).appendingPathExtension(ext)
        let message: String
        do {
            try replaceCover(at: destination) {
                try data.write(to: destination, options: .atomic)
            }
            message = "Assigned cover from Photos."
            NSLog("[ARMSX2 iOS Covers] imported photo -> %@", destination.path)
        } catch {
            message = "Cover import failed: \(error.localizedDescription)"
            NSLog("[ARMSX2 iOS Covers] photo import failed -> %@ error=%@", destination.path, error.localizedDescription)
        }

        lastCoverMessage = message
        showCoverAlert = true
        return message
    }

    @discardableResult
    func removeManagedCovers(forGameNamed gameName: String) -> Int {
        let candidates = Set(coverBaseCandidates(forGameName: gameName, metadata: [:]).map { $0.lowercased() })
        var removed = 0

        for dir in managedCoverDirectories() {
            guard let files = try? fileManager.contentsOfDirectory(at: dir, includingPropertiesForKeys: [.isRegularFileKey], options: [.skipsHiddenFiles]) else {
                continue
            }
            for file in files {
                let ext = file.pathExtension.lowercased()
                guard Self.imageExtensions.contains(ext) else { continue }
                let base = file.deletingPathExtension().lastPathComponent.lowercased()
                guard candidates.contains(base) else { continue }
                do {
                    try fileManager.removeItem(at: file)
                    removed += 1
                } catch {
                    NSLog("[ARMSX2 iOS Covers] remove failed %@ error=%@", file.path, error.localizedDescription)
                }
            }
        }

        if removed > 0 {
            lastCoverMessage = "Removed cover for \(displayName(forGameName: gameName))."
        } else {
            lastCoverMessage = "No managed cover found for \(displayName(forGameName: gameName))."
        }
        showCoverAlert = true
        return removed
    }

    func displayName(forGameName gameName: String) -> String {
        URL(fileURLWithPath: gameName).deletingPathExtension().lastPathComponent
    }

    func buildCoverCandidateURLs(forGameName gameName: String, metadata: [ARMSX2GameLibraryKey: String], template: String? = nil) -> [URL] {
        let template = (template ?? coverURLTemplate).trimmingCharacters(in: .whitespacesAndNewlines)
        guard !template.isEmpty else { return [] }

        let fileBase = displayName(forGameName: gameName)
        let title = metadata[.title]?.trimmingCharacters(in: .whitespacesAndNewlines)
        let serial = metadata[.serial]?.trimmingCharacters(in: .whitespacesAndNewlines)
        var rawURLs: [String] = []

        if template.contains("${serial}") {
            var serialValues: [String] = []
            if let serial, !serial.isEmpty {
                serialValues.append(serial)
            }
            serialValues.append(contentsOf: serialCandidates(from: fileBase))
            serialValues.append(contentsOf: titleVariants(from: fileBase))
            for value in uniqueStrings(serialValues) {
                rawURLs.append(fillTemplate(template, serial: value, title: "", fileTitle: ""))
            }
        }

        if template.contains("${title}") {
            var titleValues = titleVariants(from: title?.isEmpty == false ? title! : fileBase)
            if title != fileBase {
                titleValues.append(contentsOf: titleVariants(from: fileBase))
            }
            for value in uniqueStrings(titleValues) {
                rawURLs.append(fillTemplate(template, serial: "", title: value, fileTitle: ""))
            }
        }

        if template.contains("${filetitle}") {
            for value in uniqueStrings(titleVariants(from: fileBase)) {
                rawURLs.append(fillTemplate(template, serial: "", title: "", fileTitle: value))
            }
        }

        return uniqueStrings(rawURLs)
            .filter { !$0.contains("${") }
            .compactMap(URL.init(string:))
    }

    private func managedCoverDirectories() -> [URL] {
        let docs = URL.documentsDirectory
        let primary = primaryCoverDirectory
        let legacy = docs.appendingPathComponent("covers", isDirectory: true)
        try? fileManager.createDirectory(at: legacy, withIntermediateDirectories: true)
        return uniqueURLs([primary, legacy])
    }

    private func coverSearchDirectories(gamePath: URL?) -> [URL] {
        let docs = URL.documentsDirectory
        let iso = URL(fileURLWithPath: ARMSX2Bridge.isoDirectory(), isDirectory: true)
        var dirs = managedCoverDirectories()
        if let gamePath {
            dirs.append(gamePath.deletingLastPathComponent())
        }
        dirs.append(iso)
        dirs.append(docs)
        return uniqueURLs(dirs)
    }

    private func findCover(in directory: URL, matching candidates: [String]) -> URL? {
        findCover(in: coverFileLookup(in: directory), matching: candidates)
    }

    private func coverFileLookup(in directory: URL) -> [String: URL] {
        guard let files = try? fileManager.contentsOfDirectory(at: directory, includingPropertiesForKeys: [.isRegularFileKey], options: [.skipsHiddenFiles]) else {
            return [:]
        }

        var lookup: [String: URL] = [:]
        lookup.reserveCapacity(files.count)
        for file in files {
            let ext = file.pathExtension.lowercased()
            guard Self.imageExtensions.contains(ext) else { continue }
            if let values = try? file.resourceValues(forKeys: [.isRegularFileKey]), values.isRegularFile == false {
                continue
            }
            lookup[file.lastPathComponent.lowercased()] = file
        }
        return lookup
    }

    private func findCover(in lookup: [String: URL], matching candidates: [String]) -> URL? {
        for candidate in candidates {
            let lower = candidate.lowercased()
            for ext in Self.imageExtensions {
                if let file = lookup["\(lower).\(ext)"] {
                    return file
                }
            }
        }

        return nil
    }

    private func coverBaseCandidates(forGameName gameName: String, metadata: [ARMSX2GameLibraryKey: String]) -> [String] {
        let fileName = URL(fileURLWithPath: gameName).lastPathComponent
        let stem = URL(fileURLWithPath: fileName).deletingPathExtension().lastPathComponent
        let nestedStem = nestedDiscStem(from: stem)
        var raw: [String] = [onlineCoverBaseName(gameName), stem, fileName]

        if let serial = metadata[.serial], !serial.isEmpty {
            raw.append(serial)
        }
        if let title = metadata[.title], !title.isEmpty {
            raw.append(title)
        }
        if let nestedStem, nestedStem != stem {
            raw.append(nestedStem)
        }
        raw.append(contentsOf: titleVariants(from: stem))
        if let nestedStem {
            raw.append(contentsOf: titleVariants(from: nestedStem))
        }
        raw.append(contentsOf: serialCandidates(from: stem))
        if let nestedStem {
            raw.append(contentsOf: serialCandidates(from: nestedStem))
        }

        var result: [String] = []
        var seen = Set<String>()
        for item in raw {
            for candidate in [item, sanitizedCoverComponent(item)] {
                let trimmed = candidate.trimmingCharacters(in: .whitespacesAndNewlines)
                guard !trimmed.isEmpty else { continue }
                let key = trimmed.lowercased()
                if seen.insert(key).inserted {
                    result.append(trimmed)
                }
            }
        }
        return result
    }

    private func downloadCover(from remoteURL: URL, forGameName gameName: String, metadata: [ARMSX2GameLibraryKey: String]) async -> Bool {
        do {
            var request = URLRequest(url: remoteURL)
            request.timeoutInterval = 8
            request.cachePolicy = .reloadIgnoringLocalCacheData

            let (data, response) = try await URLSession.shared.data(for: request)
            guard let http = response as? HTTPURLResponse, http.statusCode == 200, !data.isEmpty else {
                NSLog("[ARMSX2 iOS Covers] HTTP miss %@", remoteURL.absoluteString)
                return false
            }

            guard !Task.isCancelled, let ext = imageExtension(for: data) else { return false }
            let baseName = preferredDownloadedCoverBaseName(forGameName: gameName, metadata: metadata)
            let target = primaryCoverDirectory.appendingPathComponent(baseName).appendingPathExtension(ext)
            let temp = primaryCoverDirectory.appendingPathComponent("\(baseName).download").appendingPathExtension(ext)

            guard !fileManager.fileExists(atPath: target.path) else { return false }
            if fileManager.fileExists(atPath: temp.path) {
                try fileManager.removeItem(at: temp)
            }
            try data.write(to: temp, options: .atomic)
            try fileManager.moveItem(at: temp, to: target)
            return true
        } catch {
            NSLog("[ARMSX2 iOS Covers] download failed %@ error=%@", remoteURL.absoluteString, error.localizedDescription)
            return false
        }
    }

    func assignSearchCover(_ data: Data, to game: CoverGameInfo, replace: Bool = false) throws {
        // Automatic missing-cover review must never overwrite a cover added while it was open.
        if !replace, coverURL(forGameName: game.name, gamePath: game.fileURL, metadata: game.metadata) != nil { return }
        guard let ext = imageExtension(for: data) else { throw CocoaError(.fileReadCorruptFile) }
        let folder = primaryCoverDirectory
        let stem = replace ? onlineCoverBaseName(game.name) : preferredManagedCoverBaseName(forGameName: game.name)
        let file = folder.appendingPathComponent(stem).appendingPathExtension(ext)
        try data.write(to: file, options: replace ? .atomic : .withoutOverwriting)
        if replace {
            // Preserve imported/original art. Remove only older versions of the explicit online choice.
            for other in Self.imageExtensions where other != ext {
                try? fileManager.removeItem(at: folder.appendingPathComponent(stem).appendingPathExtension(other))
            }
        }
    }

    private func onlineCoverBaseName(_ gameName: String) -> String {
        preferredManagedCoverBaseName(forGameName: gameName) + ".online-cover"
    }

    private func preferredDownloadedCoverBaseName(forGameName gameName: String, metadata: [ARMSX2GameLibraryKey: String]) -> String {
        if let serial = metadata[.serial], !serial.isEmpty {
            let sanitized = sanitizedCoverComponent(serial)
            if !sanitized.isEmpty {
                return sanitized
            }
        }
        if let title = metadata[.title], !title.isEmpty {
            let sanitized = sanitizedCoverComponent(title)
            if !sanitized.isEmpty {
                return sanitized
            }
        }
        return preferredManagedCoverBaseName(forGameName: gameName)
    }

    private func fillTemplate(_ template: String, serial: String, title: String, fileTitle: String) -> String {
        template
            .replacingOccurrences(of: "${serial}", with: urlComponent(serial))
            .replacingOccurrences(of: "${title}", with: urlComponent(title))
            .replacingOccurrences(of: "${filetitle}", with: urlComponent(fileTitle))
    }

    private func urlComponent(_ value: String) -> String {
        value.addingPercentEncoding(withAllowedCharacters: .urlPathAllowed) ?? value
    }

    private func imageExtension(for data: Data) -> String? {
        guard let imageSource = CGImageSourceCreateWithData(data as CFData, nil),
              let typeIdentifier = CGImageSourceGetType(imageSource),
              let ext = UTType(typeIdentifier as String)?.preferredFilenameExtension?.lowercased() else {
            return nil
        }

        let normalized = ext == "jpeg" ? "jpg" : ext
        return Self.imageExtensions.contains(normalized) ? normalized : nil
    }

    private func replaceCover(at destination: URL, write: () throws -> Void) throws {
        if fileManager.fileExists(atPath: destination.path) {
            try fileManager.removeItem(at: destination)
        }
        try write()
    }

    private func preferredManagedCoverBaseName(forGameName gameName: String) -> String {
        let stem = URL(fileURLWithPath: gameName).deletingPathExtension().lastPathComponent
        let sanitized = sanitizedCoverComponent(stem)
        return sanitized.isEmpty ? "cover" : sanitized
    }

    private func nestedDiscStem(from stem: String) -> String? {
        let url = URL(fileURLWithPath: stem)
        let nestedExt = url.pathExtension.lowercased()
        let discExtensions: Set<String> = ["iso", "img", "bin", "cso", "zso", "gz"]
        guard discExtensions.contains(nestedExt) else { return nil }
        let nestedStem = url.deletingPathExtension().lastPathComponent
        return nestedStem.isEmpty ? nil : nestedStem
    }

    private func titleVariants(from base: String) -> [String] {
        let normalized = base.trimmingCharacters(in: .whitespacesAndNewlines)
        let spaceNormalized = normalized.replacingOccurrences(of: "_", with: " ")
            .replacingOccurrences(of: "\\s+", with: " ", options: .regularExpression)
            .trimmingCharacters(in: .whitespacesAndNewlines)
        let stripped = strippingBracketedTags(from: spaceNormalized)
        var variants: [String] = [normalized, spaceNormalized, stripped]

        let colonToDash = spaceNormalized.replacingOccurrences(of: ":", with: " - ")
            .replacingOccurrences(of: "\\s+", with: " ", options: .regularExpression)
            .trimmingCharacters(in: .whitespacesAndNewlines)
        variants.append(colonToDash)

        let dashToColon = spaceNormalized.replacingOccurrences(of: " - ", with: ": ")
            .replacingOccurrences(of: "\\s+", with: " ", options: .regularExpression)
            .trimmingCharacters(in: .whitespacesAndNewlines)
        variants.append(dashToColon)

        let strippedDashToColon = stripped.replacingOccurrences(of: " - ", with: ": ")
            .replacingOccurrences(of: "\\s+", with: " ", options: .regularExpression)
            .trimmingCharacters(in: .whitespacesAndNewlines)
        variants.append(strippedDashToColon)

        return uniqueStrings(variants)
    }

    private func strippingBracketedTags(from base: String) -> String {
        var value = base
        for pattern in ["\\[[^\\]]*\\]", "\\([^\\)]*\\)", "\\{[^\\}]*\\}"] {
            value = value.replacingOccurrences(of: pattern, with: " ", options: .regularExpression)
        }
        return value.replacingOccurrences(of: "\\s+", with: " ", options: .regularExpression)
            .trimmingCharacters(in: .whitespacesAndNewlines)
    }

    private func serialCandidates(from base: String) -> [String] {
        let pattern = "^([A-Za-z]{4})[_-]?([0-9]{3})[._-]?([0-9]{2})"
        guard let regex = try? NSRegularExpression(pattern: pattern) else { return [] }
        let range = NSRange(base.startIndex..<base.endIndex, in: base)
        guard let match = regex.firstMatch(in: base, range: range),
              match.numberOfRanges >= 4,
              let prefixRange = Range(match.range(at: 1), in: base),
              let firstRange = Range(match.range(at: 2), in: base),
              let secondRange = Range(match.range(at: 3), in: base) else {
            return []
        }
        let prefix = String(base[prefixRange]).uppercased()
        let first = String(base[firstRange])
        let second = String(base[secondRange])
        return ["\(prefix)-\(first)\(second)", "\(prefix)_\(first).\(second)"]
    }

    private func sanitizedCoverComponent(_ input: String) -> String {
        var value = input.trimmingCharacters(in: .whitespacesAndNewlines)
        value = value.replacingOccurrences(of: "[\\\\/:*?\"<>|]", with: " ", options: .regularExpression)
        value = value.replacingOccurrences(of: "[^A-Za-z0-9._-]", with: "_", options: .regularExpression)
        value = value.replacingOccurrences(of: "_+", with: "_", options: .regularExpression)
        value = value.replacingOccurrences(of: "^_+|_+$", with: "", options: .regularExpression)
        return value
    }

    private func normalizedImageExtension(for url: URL) -> String {
        let ext = url.pathExtension.lowercased()
        return ext == "jpeg" ? "jpg" : ext
    }

    private func uniqueURLs(_ urls: [URL]) -> [URL] {
        var seen = Set<String>()
        var result: [URL] = []
        for url in urls {
            let key = url.standardizedFileURL.path
            if seen.insert(key).inserted {
                result.append(url)
            }
        }
        return result
    }

    private func uniqueStrings(_ values: [String]) -> [String] {
        var seen = Set<String>()
        var result: [String] = []
        for value in values {
            let trimmed = value.trimmingCharacters(in: .whitespacesAndNewlines)
            guard !trimmed.isEmpty else { continue }
            let key = trimmed.lowercased()
            if seen.insert(key).inserted {
                result.append(trimmed)
            }
        }
        return result
    }
}

/// The index is shared for one review session. Search locally, requesting images
/// only for visible results; neither the game path nor a library list is uploaded.
actor PS2CoverCatalog {
    private struct Tree: Decodable {
        struct Entry: Decodable { let path: String }
        let tree: [Entry]
    }

    struct Match: Identifiable, Sendable {
        let id: String
        let title: String
        fileprivate let key: String

        var url: URL {
            URL(string: "https://raw.githubusercontent.com/libretro-thumbnails/Sony_-_PlayStation_2/master/Named_Boxarts/")!
                .appendingPathComponent(id)
        }
    }

    private var index: [Match]?

    static func query(for filename: String) -> String {
        let file = URL(fileURLWithPath: filename).deletingPathExtension()
        let stem = file.pathExtension.lowercased() == "iso" ? file.deletingPathExtension().lastPathComponent : file.lastPathComponent
        let cleaned = stem.replacingOccurrences(of: #"\[[^\]]*\]|\([^)]*\)|(?i)\b[A-Z]{4}[-_. ]?\d{3}\.?\d{2}(?!\d)[._ -]*"#,
                                               with: " ", options: .regularExpression)
            .replacingOccurrences(of: "_", with: " ")
            .trimmingCharacters(in: .whitespacesAndNewlines)
        return cleaned.isEmpty ? stem : cleaned
    }

    private static func key(_ title: String) -> String {
        title.folding(options: [.caseInsensitive, .diacriticInsensitive, .widthInsensitive],
                      locale: Locale(identifier: "en_US_POSIX"))
            .split { !$0.isLetter && !$0.isNumber }.joined(separator: " ")
    }

    private func loadIndex() async throws -> [Match] {
        if let index { return index }
        let url = URL(string: "https://api.github.com/repos/libretro-thumbnails/Sony_-_PlayStation_2/git/trees/master?recursive=1")!
        let (data, response) = try await URLSession.shared.data(for: URLRequest(url: url, timeoutInterval: 25))
        guard (response as? HTTPURLResponse)?.statusCode == 200 else { throw URLError(.badServerResponse) }
        let tree = try JSONDecoder().decode(Tree.self, from: data)
        let prefix = "Named_Boxarts/"
        var entries: [Match] = []
        for entry in tree.tree where entry.path.hasPrefix(prefix) && entry.path.hasSuffix(".png") {
            try Task.checkCancellation()
            let file = String(entry.path.dropFirst(prefix.count))
            guard !file.contains("/") else { continue }
            let title = String(file.dropLast(4))
            let name = title.components(separatedBy: " (").first ?? title
            entries.append(Match(id: file, title: title, key: Self.key(name)))
        }
        guard !entries.isEmpty else { throw URLError(.cannotParseResponse) }
        index = entries
        return entries
    }

    func search(_ query: String) async throws -> [Match] {
        let key = Self.key(query)
        guard !key.isEmpty else { return [] }
        let words = key.split(separator: " ").map(String.init)
        let compact = words.joined()
        var ranked: [(Int, Match)] = []
        for match in try await loadIndex() {
            try Task.checkCancellation()
            let title = match.key
            let rank: Int
            if title == key { rank = 0 }
            else if title.hasPrefix(key + " ") { rank = 1 }
            else if title.contains(key) { rank = 2 }
            else if words.allSatisfy({ title.contains($0) }) { rank = 3 }
            else if compact.count >= 4 && title.replacingOccurrences(of: " ", with: "").contains(compact) { rank = 4 }
            else { continue }
            ranked.append((rank, match))
        }
        ranked.sort { ($0.0, $0.1.title) < ($1.0, $1.1.title) }
        return ranked.map(\.1)
    }
}

struct MissingCoverReview: View {
    let batch: CoverReviewBatch
    @Environment(\.dismiss) private var dismiss
    @State private var catalog = PS2CoverCatalog()
    @State private var current = 0
    @State private var saveError: String?

    var body: some View {
        NavigationStack {
            let game = batch.games[current]
            CoverSearchPage(game: game, catalog: catalog) { data in
                do {
                    try CoverStore.shared.assignSearchCover(data, to: game, replace: batch.replacesCover)
                    advance()
                } catch {
                    saveError = error.localizedDescription
                }
            }
            .id(current)
            .navigationTitle(batch.replacesCover ? Text("Choose Cover") : Text("Cover \(current + 1) of \(batch.games.count)"))
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    Button("Cancel") { dismiss() }
                }
                ToolbarItem(placement: .confirmationAction) {
                    if !batch.replacesCover { Button("Skip") { advance() } }
                }
            }
            .alert("Could not save cover", isPresented: Binding(
                get: { saveError != nil }, set: { if !$0 { saveError = nil } }
            )) { Button("OK") {} } message: { Text(saveError ?? "") }
        }
    }

    private func advance() {
        if current + 1 < batch.games.count { current += 1 } else { dismiss() }
    }
}

private enum CoverSearchSource: String, CaseIterable, Identifiable {
    case google = "Google Images"
    case bing = "Bing Images"
    case duckDuckGo = "DuckDuckGo Images"
    case catalog = "PS2 Catalog"

    var id: Self { self }

    func url(for query: String) -> URL? {
        guard !query.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty else { return nil }
        let base: String
        let options: [URLQueryItem]
        switch self {
        case .google:
            base = "https://www.google.com/search"
            options = [URLQueryItem(name: "udm", value: "2")]
        case .bing:
            base = "https://www.bing.com/images/search"
            options = []
        case .duckDuckGo:
            base = "https://duckduckgo.com/"
            options = [URLQueryItem(name: "ia", value: "images"), URLQueryItem(name: "iax", value: "images")]
        case .catalog: return nil
        }
        var url = URLComponents(string: base)
        url?.queryItems = [URLQueryItem(name: "q", value: query)] + options
        // A literal plus must not be decoded as a form-encoded space.
        if let encoded = url?.percentEncodedQuery {
            url?.percentEncodedQuery = encoded.replacingOccurrences(of: "+", with: "%2B")
        }
        return url?.url
    }
}

private struct CoverSearchPage: View {
    let game: CoverGameInfo
    let catalog: PS2CoverCatalog
    let choose: (Data) -> Void
    @State private var query: String
    @State private var submittedQuery: String
    @State private var source: CoverSearchSource = .google
    @FocusState private var editingQuery: Bool

    private var filename: String { game.fileURL?.lastPathComponent ?? game.name }

    init(game: CoverGameInfo, catalog: PS2CoverCatalog, choose: @escaping (Data) -> Void) {
        self.game = game
        self.catalog = catalog
        self.choose = choose
        let filename = game.fileURL?.lastPathComponent ?? game.name
        _query = State(initialValue: filename)
        _submittedQuery = State(initialValue: filename)
    }

    var body: some View {
        VStack(spacing: 8) {
            Text(verbatim: filename)
                .font(.subheadline.weight(.semibold))
                .lineLimit(1)
                .padding(.horizontal)
            HStack {
                TextField("Search for cover art", text: $query)
                    .textFieldStyle(.roundedBorder)
                    .autocorrectionDisabled()
                    .textInputAutocapitalization(.never)
                    .submitLabel(.search)
                    .focused($editingQuery)
                    .onSubmit(submit)
                Button(action: submit) {
                    Image(systemName: "magnifyingglass")
                        .frame(minWidth: 36, minHeight: 44)
                }
                .accessibilityLabel("Search")
            }
            .padding(.horizontal)
            Picker("Image source", selection: $source) {
                ForEach(CoverSearchSource.allCases) { provider in
                    Text(provider.rawValue).tag(provider)
                }
            }
            .pickerStyle(.menu)
            .onChange(of: source) { _, _ in submit() }
            if source == .catalog {
                let term = submittedQuery == filename ? PS2CoverCatalog.query(for: filename) : submittedQuery
                CatalogCoverResults(query: term, catalog: catalog, choose: choose)
                    .padding(.horizontal)
            } else if let url = source.url(for: submittedQuery) {
                WebCoverResults(url: url, choose: choose)
                    .id(url)
            } else {
                ContentUnavailableView("Search for a cover", systemImage: "magnifyingglass")
            }
        }
    }

    private func submit() {
        submittedQuery = query
        editingQuery = false
    }
}

private struct CatalogCoverResults: View {
    let query: String
    let catalog: PS2CoverCatalog
    let choose: (Data) -> Void
    @State private var retry = 0
    @State private var matches: [PS2CoverCatalog.Match]?
    @State private var errorMessage: String?

    var body: some View {
        VStack(spacing: 12) {
            Text("Tap a Libretro cover to save it, or skip this game.")
                .font(.footnote).foregroundStyle(.secondary)
            if let errorMessage {
                ContentUnavailableView {
                    Label("Cover search unavailable", systemImage: "wifi.exclamationmark")
                } description: { Text(errorMessage) } actions: {
                    Button("Retry") { retry += 1 }
                }
            } else if let matches {
                if matches.isEmpty {
                    ContentUnavailableView("No matching covers", systemImage: "photo",
                                           description: Text("Try Google Images or another source above."))
                } else {
                    ScrollView {
                        LazyVGrid(columns: [GridItem(.adaptive(minimum: 132), spacing: 16)], spacing: 20) {
                            ForEach(matches) { match in
                                CoverSearchTile(match: match, choose: choose)
                            }
                        }
                        .padding(.bottom)
                    }
                    .scrollDismissesKeyboard(.immediately)
                }
            } else {
                ProgressView("Finding covers…").frame(maxHeight: .infinity)
            }
        }
        .task(id: "\(retry):\(query)") {
            errorMessage = nil
            matches = nil
            do {
                let found = try await catalog.search(query)
                try Task.checkCancellation()
                matches = found
            } catch {
                if !Task.isCancelled { errorMessage = error.localizedDescription }
            }
        }
    }
}

private struct CoverSearchTile: View {
    let match: PS2CoverCatalog.Match
    let choose: (Data) -> Void
    @State private var preview: (image: CGImage, original: Data)?
    @State private var failed = false
    @State private var retry = 0

    var body: some View {
        Button {
            if let preview { choose(preview.original) } else if failed { retry += 1 }
        } label: {
            VStack {
                RoundedRectangle(cornerRadius: 10)
                    .fill(.quaternary)
                    .aspectRatio(0.71, contentMode: .fit)
                    .overlay {
                        if let preview {
                            Image(decorative: preview.image, scale: 1)
                                .resizable().scaledToFit().clipShape(.rect(cornerRadius: 10))
                        } else if failed {
                            Label("Retry", systemImage: "arrow.clockwise")
                        } else {
                            ProgressView()
                        }
                    }
                Text(verbatim: match.title).font(.caption).lineLimit(3, reservesSpace: true)
            }
        }
        .buttonStyle(.plain)
        .disabled(preview == nil && !failed)
        .task(id: retry) {
            guard preview == nil else { return }
            failed = false
            do {
                let result = try await Self.fetch(match.url)
                try Task.checkCancellation()
                preview = result
            } catch {
                if !Task.isCancelled { failed = true }
            }
        }
    }

    nonisolated private static func fetch(_ url: URL) async throws -> (CGImage, Data) {
        let (data, response) = try await URLSession.shared.data(for: URLRequest(url: url, timeoutInterval: 15))
        try Task.checkCancellation()
        let options: [CFString: Any] = [
            kCGImageSourceCreateThumbnailFromImageAlways: true,
            kCGImageSourceThumbnailMaxPixelSize: 360,
            kCGImageSourceShouldCacheImmediately: true
        ]
        guard (response as? HTTPURLResponse)?.statusCode == 200, data.count <= 10_000_000,
              let source = CGImageSourceCreateWithData(data as CFData, nil),
              CGImageSourceGetStatus(source) == .statusComplete,
              let image = CGImageSourceCreateThumbnailAtIndex(source, 0, options as CFDictionary)
        else { throw URLError(.cannotDecodeContentData) }
        return (image, data)
    }
}

@MainActor
@Observable
private final class CoverBrowserState {
    weak var webView: WKWebView?
    var canGoBack = false
    var canGoForward = false
    var loading = true
    var error: String?

    func update(from webView: WKWebView) {
        canGoBack = webView.canGoBack
        canGoForward = webView.canGoForward
    }
}

private struct WebCoverImage: Identifiable {
    let id = UUID()
    let original: String?
    let displayed: String
}

private struct WebCoverResults: View {
    let url: URL
    let choose: (Data) -> Void
    @State private var browser = CoverBrowserState()
    @State private var picking = false
    @State private var selection: WebCoverImage?
    @State private var confirmedCover: Data?

    var body: some View {
        VStack(spacing: 4) {
            ZStack {
                CoverSearchBrowser(url: url, state: browser, picking: picking) { image in
                    picking = false
                    selection = image
                }
                if let error = browser.error {
                    ContentUnavailableView {
                        Label("Image search couldn’t load", systemImage: "wifi.exclamationmark")
                    } description: {
                        Text(error)
                    } actions: {
                        Button("Retry", action: reload)
                    }
                    .frame(maxWidth: .infinity, maxHeight: .infinity)
                    .background(.background)
                }
            }
            .overlay(alignment: .top) {
                if browser.loading { ProgressView().padding(8).allowsHitTesting(false) }
            }
            if picking {
                Text("Tap a cover image on the page.")
                    .font(.footnote).foregroundStyle(.secondary)
                    .accessibilityAddTraits(.updatesFrequently)
            }
            CoverBrowserToolbar(canGoBack: browser.canGoBack, canGoForward: browser.canGoForward, picking: $picking) {
                browser.webView?.goBack()
            } forward: {
                browser.webView?.goForward()
            } reload: {
                reload()
            }
        }
        .sheet(item: $selection, onDismiss: {
            guard let data = confirmedCover else { return }
            confirmedCover = nil
            choose(data)
        }) { image in
            WebCoverConfirmation(image: image) { confirmedCover = $0 }
        }
    }

    private func reload() {
        if let view = browser.webView, view.url != nil { view.reload() }
        else { browser.webView?.load(URLRequest(url: url)) }
    }
}

private struct CoverBrowserToolbar: View {
    let canGoBack: Bool
    let canGoForward: Bool
    @Binding var picking: Bool
    let back: () -> Void
    let forward: () -> Void
    let reload: () -> Void

    var body: some View {
        HStack(spacing: 12) {
            Button(action: back) {
                Label("Previous page", systemImage: "chevron.backward")
            }
            .disabled(!canGoBack)
            Button(action: forward) {
                Label("Next page in history", systemImage: "chevron.forward")
            }
            .disabled(!canGoForward)
            Button(action: reload) {
                Label("Reload", systemImage: "arrow.clockwise")
            }
            Spacer(minLength: 0)
            Button {
                picking.toggle()
            } label: {
                Label(picking ? "Cancel Pick" : "Pick Image", systemImage: picking ? "xmark" : "photo.badge.checkmark")
                    .labelStyle(.titleAndIcon)
                    .lineLimit(1)
            }
            .buttonStyle(.borderedProminent)
        }
        .labelStyle(.iconOnly)
        .padding(.horizontal)
        .frame(minHeight: 44)
    }
}

private struct CoverSearchBrowser: UIViewRepresentable {
    let url: URL
    let state: CoverBrowserState
    let picking: Bool
    let didPick: (WebCoverImage) -> Void

    func makeCoordinator() -> Coordinator { Coordinator(state: state, didPick: didPick) }

    func makeUIView(context: Context) -> WKWebView {
        let config = WKWebViewConfiguration()
        config.websiteDataStore = .nonPersistent()
        config.preferences.javaScriptCanOpenWindowsAutomatically = false
        config.userContentController.add(context.coordinator, contentWorld: Coordinator.world, name: "coverImage")
        config.userContentController.addUserScript(WKUserScript(
            source: Self.imagePicker, injectionTime: .atDocumentStart,
            forMainFrameOnly: true, in: Coordinator.world
        ))
        let webView = WKWebView(frame: .zero, configuration: config)
        webView.navigationDelegate = context.coordinator
        webView.uiDelegate = context.coordinator
        webView.allowsBackForwardNavigationGestures = true
        state.webView = webView
        webView.load(URLRequest(url: url))
        return webView
    }

    func updateUIView(_ webView: WKWebView, context: Context) {
        context.coordinator.didPick = didPick
        guard context.coordinator.picking != picking else { return }
        context.coordinator.picking = picking
        context.coordinator.applyPickingMode(to: webView)
    }

    static func dismantleUIView(_ webView: WKWebView, coordinator: Coordinator) {
        webView.stopLoading()
        webView.configuration.userContentController.removeScriptMessageHandler(
            forName: "coverImage", contentWorld: Coordinator.world
        )
        webView.navigationDelegate = nil
        webView.uiDelegate = nil
    }

    @MainActor
    final class Coordinator: NSObject, WKScriptMessageHandler, WKNavigationDelegate, WKUIDelegate {
        static let world = WKContentWorld.world(name: "ARMSX2.CoverPicker")
        let state: CoverBrowserState
        var didPick: (WebCoverImage) -> Void
        var picking = false

        init(state: CoverBrowserState, didPick: @escaping (WebCoverImage) -> Void) {
            self.state = state
            self.didPick = didPick
        }

        func applyPickingMode(to webView: WKWebView) {
            webView.evaluateJavaScript("globalThis.pickingCover = \(picking)", in: nil, in: Self.world, completionHandler: nil)
        }

        func userContentController(_ controller: WKUserContentController, didReceive message: WKScriptMessage) {
            guard picking, message.frameInfo.isMainFrame,
                  let fields = message.body as? [String: String],
                  let displayed = fields["displayed"], !displayed.isEmpty else { return }
            picking = false
            didPick(WebCoverImage(original: fields["original"], displayed: displayed))
        }

        func webView(_ webView: WKWebView, didStartProvisionalNavigation navigation: WKNavigation!) {
            state.error = nil
            state.loading = true
        }

        func webView(_ webView: WKWebView, didCommit navigation: WKNavigation!) {
            applyPickingMode(to: webView)
            state.update(from: webView)
        }

        func webView(_ webView: WKWebView, didFinish navigation: WKNavigation!) {
            state.loading = false
            state.update(from: webView)
        }

        func webView(_ webView: WKWebView, didFailProvisionalNavigation navigation: WKNavigation!, withError error: Error) {
            report(error, webView: webView)
        }

        func webView(_ webView: WKWebView, didFail navigation: WKNavigation!, withError error: Error) {
            report(error, webView: webView)
        }

        func webViewWebContentProcessDidTerminate(_ webView: WKWebView) {
            state.loading = false
            state.error = String(localized: "The browser closed this page. Reload to try again.")
        }

        private func report(_ error: Error, webView: WKWebView) {
            guard (error as NSError).code != NSURLErrorCancelled else { return }
            state.loading = false
            state.error = error.localizedDescription
            state.update(from: webView)
        }

        func webView(_ webView: WKWebView, decidePolicyFor action: WKNavigationAction) async -> WKNavigationActionPolicy {
            guard let scheme = action.request.url?.scheme?.lowercased(),
                  scheme == "https" || scheme == "http" || scheme == "about" else { return .cancel }
            return .allow
        }

        func webView(_ webView: WKWebView, createWebViewWith configuration: WKWebViewConfiguration,
                     for action: WKNavigationAction, windowFeatures: WKWindowFeatures) -> WKWebView? {
            if action.targetFrame == nil, action.navigationType == .linkActivated,
               let scheme = action.request.url?.scheme?.lowercased(), scheme == "https" || scheme == "http" {
                webView.load(action.request)
            }
            return nil
        }
    }

    // Isolated world: pages cannot invoke the native picker directly. Browsing
    // stays untouched unless the player explicitly switches to image-picking mode.
    private static let imagePicker = #"""
    document.addEventListener("click", (event) => {
        if (!globalThis.pickingCover || !event.isTrusted) return;
        const target = event.target;
        if (!(target instanceof Element)) return;
        const candidate = target.closest("img") || target.closest("a, button, [role=button]")?.querySelector("img");
        if (!candidate || candidate.naturalWidth < 40 || candidate.naturalHeight < 40) return;
        const displayed = candidate.currentSrc || candidate.src;
        if (!displayed || displayed.length > 14000000) return;
        let original = "";
        const link = candidate.closest("a") || target.closest("a");
        if (link) {
            try { original = new URL(link.href).searchParams.get("imgurl") || ""; } catch {}
            try {
                if (!original) original = JSON.parse(link.getAttribute("m") || "{}").murl || "";
            } catch {}
        }
        event.preventDefault();
        event.stopImmediatePropagation();
        globalThis.pickingCover = false;
        window.webkit.messageHandlers.coverImage.postMessage({
            displayed, original: typeof original === "string" && original.length < 10000 ? original : ""
        });
    }, true);
    """#
}


private struct WebCoverConfirmation: View {
    let image: WebCoverImage
    let choose: (Data) -> Void
    @Environment(\.dismiss) private var dismiss
    @State private var state: ImageState = .loading

    private enum ImageState {
        case loading
        case ready(CGImage, Data)
        case failed
    }

    var body: some View {
        NavigationStack {
            Group {
                switch state {
                case .loading:
                    ProgressView("Preparing image…")
                case let .ready(preview, _):
                    Image(decorative: preview, scale: 1)
                        .resizable()
                        .scaledToFit()
                        .padding()
                        .accessibilityLabel("Selected cover")
                case .failed:
                    ContentUnavailableView("Can’t use this image", systemImage: "photo.badge.exclamationmark",
                                           description: Text("Go back and choose another result, or open an image preview first."))
                }
            }
            .frame(maxWidth: .infinity, maxHeight: .infinity)
            .navigationTitle("Preview Cover")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    Button("Back") { dismiss() }
                }
                ToolbarItem(placement: .confirmationAction) {
                    if case let .ready(_, data) = state {
                        Button("Use Cover") {
                            choose(data)
                            dismiss()
                        }
                    }
                }
            }
            .task {
                let result = await WebCoverData.load(image)
                guard !Task.isCancelled else { return }
                if let result { state = .ready(result.0, result.1) } else { state = .failed }
            }
        }
    }
}

private enum WebCoverData {
    private static let maxBytes = 10_000_000

    nonisolated static func load(_ image: WebCoverImage) async -> (CGImage, Data)? {
        // Prefer a provider's original URL when it is available. An already
        // displayed thumbnail still works if that server blocks direct downloads.
        for link in [image.original, image.displayed].compactMap({ $0 }) where !link.isEmpty {
            if Task.isCancelled { return nil }
            if let data = try? await bytes(from: link),
               let result = preview(from: data) {
                return result
            }
        }
        return nil
    }

    nonisolated private static func bytes(from link: String) async throws -> Data {
        if link.hasPrefix("data:image/"),
           let comma = link.firstIndex(of: ","),
           link[..<comma].hasSuffix(";base64"),
           link.utf8.count <= 14_000_000,
           let data = Data(base64Encoded: String(link[link.index(after: comma)...])) {
            return data
        }
        guard let url = URL(string: link), url.scheme == "https", url.host != nil,
              link.utf8.count < 10_000 else { throw URLError(.badURL) }

        // Do not share browser cookies or write a large response into memory.
        let session = URLSession(configuration: .ephemeral)
        defer { session.invalidateAndCancel() }
        let (file, response) = try await session.download(for: URLRequest(url: url, timeoutInterval: 10))
        defer { try? FileManager.default.removeItem(at: file) }
        try Task.checkCancellation()
        guard let http = response as? HTTPURLResponse, http.statusCode == 200,
              http.url?.scheme == "https",
              let size = try file.resourceValues(forKeys: [.fileSizeKey]).fileSize,
              size <= maxBytes else { throw URLError(.cannotDecodeContentData) }
        return try Data(contentsOf: file)
    }

    nonisolated private static func preview(from data: Data) -> (CGImage, Data)? {
        let options = [
            kCGImageSourceCreateThumbnailFromImageAlways: true,
            kCGImageSourceCreateThumbnailWithTransform: true,
            kCGImageSourceThumbnailMaxPixelSize: 1400,
            kCGImageSourceShouldCacheImmediately: true
        ] as CFDictionary
        guard data.count <= maxBytes,
              let source = CGImageSourceCreateWithData(data as CFData, nil),
              CGImageSourceGetStatus(source) == .statusComplete,
              let preview = CGImageSourceCreateThumbnailAtIndex(source, 0, options)
        else { return nil }

        // Normalize the chosen frame for the existing cover loader (e.g. GIF
        // thumbnails and thumbnails tagged with an orientation).
        let output = NSMutableData()
        guard let encoder = CGImageDestinationCreateWithData(output, UTType.jpeg.identifier as CFString, 1, nil)
        else { return nil }
        CGImageDestinationAddImage(encoder, preview, [kCGImageDestinationLossyCompressionQuality: 0.91] as CFDictionary)
        guard CGImageDestinationFinalize(encoder) else { return nil }
        return (preview, output as Data)
    }
}

#Preview("Cover browser controls") {
    VStack {
        CoverBrowserToolbar(canGoBack: true, canGoForward: false, picking: .constant(false),
                            back: {}, forward: {}, reload: {})
        CoverBrowserToolbar(canGoBack: false, canGoForward: false, picking: .constant(true),
                            back: {}, forward: {}, reload: {})
    }
}
