// SPDX-License-Identifier: GPL-3.0+
import CryptoKit
import Foundation

private extension Data {
    func word(_ offset: Int) throws -> Int {
        guard offset >= 0, offset + 4 <= count else { throw SaveFailure.invalid }
        return Int(self[offset]) | (Int(self[offset + 1]) << 8) | (Int(self[offset + 2]) << 16) | (Int(self[offset + 3]) << 24)
    }

    mutating func put(_ value: Int, at offset: Int, bytes: Int = 4) {
        for i in 0..<bytes { self[offset + i] = UInt8(truncatingIfNeeded: value >> (8 * i)) }
    }

    func entryName(at offset: Int) throws -> String {
        guard offset + 32 <= count,
              let name = String(bytes: self[offset..<(offset + 32)].prefix { $0 != 0 }, encoding: .utf8),
              PS2SaveStorage.validName(name) else { throw SaveFailure.invalid }
        return name
    }
}

/// Keep original exports in Documents. A new card becomes visible to the
/// emulator only after its complete contents have passed validation.
actor PS2SaveStorage {
    static let shared = PS2SaveStorage()
    private let fm = FileManager.default
    private static let extensions = ["zip", "psv", "psu", "ps2", "mc2"]
    private static let signature = Data("Sony PS2 Memory Card Format ".utf8)

    static func validName(_ name: String) -> Bool {
        !name.isEmpty && name.utf8.count <= 32 && !name.hasPrefix(".") &&
        !name.lowercased().hasPrefix("_pcsx2_") && !name.hasSuffix(" ") &&
        !name.unicodeScalars.contains { CharacterSet.controlCharacters.contains($0) } &&
        !name.contains { "/\\:<>?*|\"".contains($0) }
    }

    // Directories exported as PSU have two dot entries, 512-byte metadata
    // records and file bodies rounded up to clusters of 1024 bytes.
    static func makePSU(directory: String, files: [String: Data]) throws -> Data {
        guard validName(directory), (1...64).contains(files.count) else { throw SaveFailure.invalid }
        func record(_ name: String, mode: Int, size: Int) -> Data {
            var data = Data(count: 512)
            data.put(mode, at: 0, bytes: 2)
            data.put(size, at: 4)
            data.replaceSubrange(64..<(64 + name.utf8.count), with: name.utf8)
            return data
        }
        var out = record(directory, mode: 0x8427, size: files.count + 2)
        out.append(record(".", mode: 0x8427, size: 0))
        out.append(record("..", mode: 0x8427, size: 0))
        for name in files.keys.sorted() {
            guard validName(name), let file = files[name] else { throw SaveFailure.invalid }
            out.append(record(name, mode: 0x8497, size: file.count))
            out.append(file)
            out.append(Data(repeating: 255, count: (1024 - file.count % 1024) % 1024))
        }
        return out
    }

    private struct Contents {
        let name: String
        var files: [String: Data] = [:]
    }

    private func decode(_ data: Data, psv: Bool, serial: String) throws -> Contents {
        let count: Int
        var cursor: Int
        var folder: Contents
        if psv {
            guard data.starts(with: [0, 86, 83, 80]), try data.word(0x3c) == 2 else { throw SaveFailure.invalid }
            count = try data.word(0x64)
            folder = try Contents(name: data.entryName(at: 0x80))
            cursor = 0xa0
        } else {
            guard data.count >= 1536, data[0] & 0x20 != 0,
                  data[576] == 46, data[1088] == 46, data[1089] == 46 else { throw SaveFailure.invalid }
            count = try data.word(4) - 2
            folder = try Contents(name: data.entryName(at: 64))
            cursor = 1536
        }
        guard (1...128).contains(count) else { throw SaveFailure.invalid }
        guard folder.name.hasPrefix("B"), folder.name.dropFirst(2).uppercased().hasPrefix(serial) else {
            throw SaveFailure.mismatch
        }
        var names = Set<String>()
        var clusters = 0
        for _ in 0..<count {
            let name = try data.entryName(at: cursor + (psv ? 24 : 64))
            let size = try data.word(cursor + (psv ? 16 : 4))
            let start = psv ? try data.word(cursor + 56) : cursor + 512
            clusters += (size + 1023) / 1024
            guard names.insert(name.lowercased()).inserted, start + size <= data.count,
                  !psv || start >= 0xa0 + 60 * count, clusters < 7900 else { throw SaveFailure.invalid }
            folder.files[name] = data.subdata(in: start..<(start + size))
            cursor += psv ? 60 : 512 + ((size + 1023) / 1024) * 1024
        }
        guard folder.files.contains(where: { $0.key.lowercased() == "icon.sys" && $0.value.starts(with: "PS2D".utf8) })
        else { throw SaveFailure.invalid }
        return folder
    }

    // FolderMemoryCard reconstructs the FAT and root from this 8 MiB geometry.
    // Never trust a downloaded superblock to describe a host-side folder.
    private static func superblock() -> Data {
        var block = Data(count: 8192)
        let header = Data("Sony PS2 Memory Card Format 1.2.0.0".utf8)
        block.replaceSubrange(0..<header.count, with: header)
        block.put(512, at: 0x28, bytes: 2)
        block.put(2, at: 0x2a, bytes: 2)
        block.put(16, at: 0x2c, bytes: 2)
        block.put(8192, at: 0x30)
        block.put(41, at: 0x34)
        block.put(8135, at: 0x38)
        block.put(1023, at: 0x40)
        block.put(1022, at: 0x44)
        block.put(8, at: 0x50)
        for i in 0xd0..<0x150 { block[i] = 0xff }
        block[0x150] = 2
        block[0x151] = 0x52
        return block
    }

    private func directory(_ serial: String) throws -> URL {
        guard !serial.isEmpty, PS2SaveCatalog.serial(serial) == serial else { throw SaveFailure.mismatch }
        let root = URL.documentsDirectory.appending(path: "PS2 Saves", directoryHint: .isDirectory)
        let dir = root.appending(path: serial, directoryHint: .isDirectory)
        for url in [root, dir] {
            try fm.createDirectory(at: url, withIntermediateDirectories: true)
            guard try url.resourceValues(forKeys: [.isSymbolicLinkKey]).isSymbolicLink != true else { throw SaveFailure.invalid }
        }
        return dir
    }

    func downloads(_ serial: String) throws -> [URL] {
        let dir = try directory(serial)
        let keys: Set<URLResourceKey> = [.isRegularFileKey, .isSymbolicLinkKey]
        return try fm.contentsOfDirectory(at: dir, includingPropertiesForKeys: Array(keys), options: .skipsHiddenFiles)
            .filter { url in
                guard let v = try? url.resourceValues(forKeys: keys) else { return false }
                return v.isRegularFile == true && v.isSymbolicLink != true && Self.extensions.contains(url.pathExtension.lowercased())
            }.sorted { $0.lastPathComponent.localizedStandardCompare($1.lastPathComponent) == .orderedAscending }
    }

    private func read(_ url: URL) throws -> Data {
        let v = try url.resourceValues(forKeys: [.fileSizeKey, .isRegularFileKey, .isSymbolicLinkKey])
        guard v.isRegularFile == true, v.isSymbolicLink != true, let size = v.fileSize, size <= 9 * 1024 * 1024 else {
            throw SaveFailure.tooLarge
        }
        return try Data(contentsOf: url)
    }

    private func contents(_ file: URL, serial: String) throws -> Contents? {
        let ext = file.pathExtension.lowercased()
        let data = try read(file)
        switch ext {
        case "zip":
            guard let psv = ARMSX2Bridge.readPSVArchive(file) else { throw SaveFailure.invalid }
            return try decode(psv, psv: true, serial: serial)
        case "psu", "psv":
            return try decode(data, psv: ext == "psv", serial: serial)
        case "mc2", "ps2":
            guard data.count == (ext == "mc2" ? 8388608 : 8650752),
                  data.starts(with: Self.signature), try data.word(0x30) == 8192,
                  try data.word(0x28) == 0x00020200 else { throw SaveFailure.invalid }
            return nil
        default: throw SaveFailure.invalid
        }
    }

    func store(_ data: Data, ext: String, title: String, serial: String) throws -> URL {
        guard Self.extensions.contains(ext), data.count <= 9 * 1024 * 1024 else { throw SaveFailure.invalid }
        let dir = try directory(serial)
        let hash = SHA256.hash(data: data).prefix(10).map { String(format: "%02x", $0) }.joined()
        let suffix = " - \(hash).\(ext)"
        if try downloads(serial).contains(where: { $0.lastPathComponent.hasSuffix(suffix) }) { throw SaveFailure.duplicate }
        let name = title.filter { $0.isASCII && ($0.isLetter || $0.isNumber || " -_()".contains($0)) }
            .trimmingCharacters(in: .whitespaces).prefix(84)
        let url = dir.appendingPathComponent((name.isEmpty ? serial : String(name)) + suffix)
        let temporary = dir.appendingPathComponent("." + UUID().uuidString + "." + ext)
        try data.write(to: temporary, options: .withoutOverwriting)
        defer { try? fm.removeItem(at: temporary) }
        _ = try contents(temporary, serial: serial)
        try Task.checkCancellation()
        try fm.moveItem(at: temporary, to: url)
        return url
    }

    func importFile(_ url: URL, serial: String) throws -> URL {
        let access = url.startAccessingSecurityScopedResource()
        defer { if access { url.stopAccessingSecurityScopedResource() } }
        return try store(read(url), ext: url.pathExtension.lowercased(),
                         title: url.deletingPathExtension().lastPathComponent, serial: serial)
    }

    func deleteDownload(_ file: URL, serial: String) throws {
        guard try downloads(serial).contains(file) else { throw SaveFailure.invalid }
        try fm.removeItem(at: file)
    }

    func install(_ file: URL, serial: String, cards: URL) throws -> String {
        guard try downloads(serial).contains(file) else { throw SaveFailure.invalid }
        let folder = try contents(file, serial: serial)
        let token = UUID().uuidString
        let card = "\(serial) - \(token.prefix(8))." + (folder == nil ? file.pathExtension.lowercased() : "ps2")
        let destination = cards.appendingPathComponent(card)
        let staging = cards.appendingPathComponent(".install-\(token)")
        defer { try? fm.removeItem(at: staging) }
        if let folder {
            let save = staging.appendingPathComponent(folder.name)
            try fm.createDirectory(at: save, withIntermediateDirectories: true)
            try Self.superblock().write(to: staging.appendingPathComponent("_pcsx2_superblock"))
            for (name, body) in folder.files {
                try body.write(to: save.appendingPathComponent(name), options: .withoutOverwriting)
            }
        } else {
            try fm.copyItem(at: file, to: staging)
        }
        try Task.checkCancellation()
        try fm.moveItem(at: staging, to: destination)
        return card
    }
}
