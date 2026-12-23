// GameDisplayNameStore.swift — persistent user-assigned library titles
// SPDX-License-Identifier: GPL-3.0+

import Foundation

@MainActor
final class GameDisplayNameStore {
    static let shared = GameDisplayNameStore()

    private static let defaultsKey = "ARMSX2iOSGameDisplayNames"
    private var namesByIdentifier: [String: String]

#if !ARMSX2_APP_STORE
    /// Off, every game goes by its own name; the given names are kept.
    static var showsCustomNames: Bool {
        get { UserDefaults.standard.object(forKey: "ps2.customNames") as? Bool ?? true }
        set { UserDefaults.standard.set(newValue, forKey: "ps2.customNames") }
    }
#endif

    private init(defaults: UserDefaults = .standard) {
        namesByIdentifier = defaults.dictionary(forKey: Self.defaultsKey)?
            .compactMapValues { $0 as? String } ?? [:]
    }

    func displayName(
        for identifier: String,
        fallback: String
    ) -> String {
#if !ARMSX2_APP_STORE
        guard Self.showsCustomNames else { return fallback }
#endif
        return namesByIdentifier[identifier] ?? fallback
    }

    /// The given name, also while given names are not shown: Rename starts from it, or it would be lost unseen.
    func givenName(for identifier: String) -> String? {
        namesByIdentifier[identifier]
    }

    func setDisplayName(
        _ proposedName: String,
        for identifier: String,
        fallback: String
    ) {
        let name = sanitizedName(proposedName)
        if name.isEmpty || name == fallback {
            namesByIdentifier.removeValue(forKey: identifier)
        } else {
            namesByIdentifier[identifier] = name
        }
        UserDefaults.standard.set(
            namesByIdentifier,
            forKey: Self.defaultsKey
        )
    }

    func moveDisplayName(from oldIdentifier: String, to newIdentifier: String) {
        guard let name = namesByIdentifier.removeValue(forKey: oldIdentifier) else { return }
        namesByIdentifier[newIdentifier] = name
        UserDefaults.standard.set(namesByIdentifier, forKey: Self.defaultsKey)
    }

    func copyDisplayName(from oldIdentifier: String, to newIdentifier: String) {
        guard let name = namesByIdentifier[oldIdentifier] else { return }
        namesByIdentifier[newIdentifier] = name
        UserDefaults.standard.set(namesByIdentifier, forKey: Self.defaultsKey)
    }

    private func sanitizedName(_ value: String) -> String {
        value
            .components(separatedBy: .newlines)
            .joined(separator: " ")
            .trimmingCharacters(in: .whitespacesAndNewlines)
            .prefix(120)
            .description
    }
}
