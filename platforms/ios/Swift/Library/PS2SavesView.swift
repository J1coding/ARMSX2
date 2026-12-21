// SPDX-License-Identifier: GPL-3.0+
import SwiftUI
import UniformTypeIdentifiers

struct PS2SavesView: View {
    let game: ISOEntry
    let controllerInput: MenuControllerInputRouter?
    @Environment(\.dismiss) private var dismiss
    @State private var source: SaveSource = .apollo
    @State private var results: [CommunitySave] = []
    @State private var downloads: [URL] = []
    @State private var loading = false
    @State private var failure: String?
    @State private var message: String?
    @State private var refresh = 0
    @State private var picking = false
    @State private var deleting: URL?
    @State private var installing: URL?
    @State private var active: String?
    @State private var operation: Task<Void, Never>?
    @State private var showCards = false
    @State private var query = ""

    private var serial: String { PS2SaveCatalog.serial(game.metadata[.serial] ?? "") }
    private var busy: Bool { active != nil }

    var body: some View {
        NavigationStack {
            Form {
                Section("Game") {
                    Text(verbatim: game.displayName).font(.headline)
                    if serial.isEmpty {
                        Label("No disc serial found. Launch the game once and refresh the library.", systemImage: "info.circle")
                    } else {
                        LabeledContent("Serial", value: serial)
                    }
                }
                if let message {
                    Section {
                        Text(verbatim: message).font(.callout)
                        Button("Dismiss") { self.message = nil }
                    }
                }
                if !serial.isEmpty { localSection }
                Section {
                    NavigationLink("Memory Cards", value: "cards")
                } footer: {
                    Text("Installing creates a separate card. Assign it to a slot in Memory Cards, then restart the game. Save states are separate.")
                }
                if !serial.isEmpty { catalogSection }
            }
            .scrollContentBackground(.hidden)
            .background(Color.clear)
            .navigationTitle("PS2 Saves")
            .navigationBarTitleDisplayMode(.inline)
            .navigationDestination(for: String.self) { _ in
                MemoryCardSettingsView()
                    .onAppear { showCards = true }
                    .onDisappear { showCards = false }
            }
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    Button("Done") { dismiss() }
                }
            }
        }
        .glassSurface(clear: false, cornerRadius: 26)
        .controllerNavigationOrbOverlay(controllerInput: controllerInput)
        .controllerAccessibilityNavigation(controllerInput: controllerInput,
            isActive: !picking && deleting == nil && installing == nil && !showCards,
            scopeKey: "ps2.saves.\(serial)", priority: 640,
            onBack: { dismiss(); return true })
        .task { await reloadLocal() }
        .task(id: "\(source.id).\(refresh)") { await loadCatalog() }
        .onDisappear { operation?.cancel() }
        .fileImporter(isPresented: $picking, allowedContentTypes: [.data]) { result in
            switch result {
            case .success(let url):
                run("import") {
                    _ = try await PS2SaveStorage.shared.importFile(url, serial: serial)
                    return "Save imported into Downloads."
                }
            case .failure(let error):
                if !FileImportHandler.isUserCancelledPickerError(error) { message = error.localizedDescription }
            }
        }
        .alert("Create a New Memory Card?", isPresented: presented($installing), presenting: installing) { url in
            Button("Cancel", role: .cancel) {}
            Button("Create Card") {
                run(url.lastPathComponent) {
                    let root = URL(fileURLWithPath: ARMSX2Bridge.memoryCardDirectory(), isDirectory: true)
                    let name = try await PS2SaveStorage.shared.install(url, serial: serial, cards: root)
                    return "Created \(name). Select it in Memory Cards to use it."
                }
            }
        } message: { url in
            Text("\(title(url))\nOnly install saves you trust. Whole cards may contain other games. Your current slots will not change.")
        }
        .alert("Delete Download?", isPresented: presented($deleting), presenting: deleting) { url in
            Button("Cancel", role: .cancel) {}
            Button("Delete", role: .destructive) {
                run("delete") {
                    try await PS2SaveStorage.shared.deleteDownload(url, serial: serial)
                    return "Download deleted. Installed cards are unchanged."
                }
            }
        } message: { url in
            Text("Remove \(title(url)) from Downloads? This won’t delete any installed memory cards.")
        }
    }

    private func presented(_ file: Binding<URL?>) -> Binding<Bool> {
        Binding(get: { file.wrappedValue != nil }, set: { if !$0 { file.wrappedValue = nil } })
    }

    private func title(_ url: URL) -> String {
        let base = url.deletingPathExtension().lastPathComponent
        return base.count > 23 && base.suffix(23).hasPrefix(" - ") ? String(base.dropLast(23)) : base
    }

    private var localSection: some View {
        Section {
            ForEach(downloads, id: \.self) { file in
                VStack(alignment: .leading, spacing: 8) {
                    Text(verbatim: title(file)).font(.subheadline.weight(.semibold))
                    HStack {
                        Text(file.pathExtension.uppercased()).font(.caption).foregroundStyle(.secondary)
                        Spacer()
                        Button("Create Card") { installing = file }
                        ShareLink(item: file) { Image(systemName: "square.and.arrow.up").frame(width: 36, height: 44) }
                        Button(role: .destructive) { deleting = file } label: {
                            Image(systemName: "trash").frame(width: 36, height: 44)
                        }.accessibilityLabel("Delete Download")
                    }.buttonStyle(.borderless)
                }
            }
            Button { picking = true } label: { Label("Import Save", systemImage: "square.and.arrow.down") }
        } header: {
            Text("Downloads (\(downloads.count))")
        } footer: {
            Text("PSV, Apollo ZIP, PSU, or 8 MB PS2 and MC2 cards. Whole cards can’t be matched to a disc automatically.")
        }
        .disabled(busy)
    }

    private var catalogSection: some View {
        Section("Download Saves") {
            Picker("Source", selection: $source) {
                ForEach(SaveSource.allCases) { repo in Text(verbatim: repo.rawValue).tag(repo) }
            }.disabled(busy)
            if loading {
                ProgressView("Checking saves…")
            } else if let failure {
                Text(verbatim: failure).foregroundStyle(.secondary)
            } else if results.isEmpty {
                Text("No matches for \(serial) in this source. Try a different source.").foregroundStyle(.secondary)
            } else {
                if results.count > 5 { TextField("Filter saves", text: $query) }
                ForEach(results.filter { query.isEmpty || $0.title.localizedCaseInsensitiveContains(query) }) { save in
                    Button {
                        run(save.id) {
                            _ = try await PS2SaveCatalog.shared.download(save, serial: serial)
                            return "Save downloaded. Use Create Card to install a copy."
                        }
                    } label: {
                        HStack {
                            Text(verbatim: save.title).multilineTextAlignment(.leading).foregroundStyle(.primary)
                            Spacer()
                            if active == save.id { ProgressView() }
                            else { Image(systemName: "icloud.and.arrow.down") }
                        }
                    }
                    .disabled(busy)
                }
            }
            Button { refresh += 1 } label: { Label("Refresh", systemImage: "arrow.clockwise") }
                .disabled(loading || busy)
            Link(destination: source.website) { Label("View Source", systemImage: "arrow.up.right.square") }
        }
    }

    private func loadCatalog() async {
        guard !serial.isEmpty else { return }
        results = []
        query = ""
        failure = nil
        loading = true
        do {
            let items = try await PS2SaveCatalog.shared.search(source, serial: serial, refresh: refresh > 0)
            try Task.checkCancellation()
            results = items
        } catch {
            if Task.isCancelled { return }
            failure = error.localizedDescription
        }
        loading = false
    }

    private func reloadLocal() async {
        guard !serial.isEmpty else { return }
        do { downloads = try await PS2SaveStorage.shared.downloads(serial) }
        catch { message = error.localizedDescription }
    }

    private func run(_ id: String, work: @escaping @MainActor () async throws -> String) {
        guard !busy else { return }
        active = id
        message = nil
        operation = Task { @MainActor in
            defer { active = nil; operation = nil }
            do {
                message = try await work()
                await reloadLocal()
            } catch {
                if !Task.isCancelled { message = error.localizedDescription }
            }
        }
    }
}
