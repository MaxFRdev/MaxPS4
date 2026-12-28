import SwiftUI
import AppKit
import UniformTypeIdentifiers

// The games MaxPS4 knows: folders added with "Ajouter un jeu" (kept as
// bookmarks) and game folders copied into ~/Documents/MaxPS4/Jeux.
struct MaxPS4MacLibraryView: View {
    let play: (URL) -> Void
    @ObservedObject private var library = MaxPS4GameFolders.shared
    @State private var importing = false
    @State private var importError: String?
    @State private var showingControls = false

    struct Entry: Identifiable {
        let id: String
        let url: URL?
        let name: String
        let icon: URL?
        let folder: MaxPS4GameFolders.Folder?
    }
    // Added folders first (the last one added on top), then the Jeux folder's
    // games; a game in both is listed once.
    private var entries: [Entry] {
        var seen = Set<String>(), list: [Entry] = []
        for folder in library.folders {
            var stale = false
            let url = try? URL(resolvingBookmarkData: folder.bookmark, bookmarkDataIsStale: &stale)
            if let url { seen.insert(url.standardizedFileURL.path) }
            let described = url.map { library.describe($0) }
            let icon = described?.icon ?? url.map { $0.appendingPathComponent("sce_sys/icon0.png") }
                .flatMap { FileManager.default.fileExists(atPath: $0.path) ? $0 : nil }
            list.append(Entry(id: folder.id.uuidString, url: url, name: described?.name ?? folder.name,
                              icon: icon, folder: folder))
        }
        for game in library.local where !seen.contains(game.url.standardizedFileURL.path) {
            list.append(Entry(id: game.id, url: game.url, name: game.name, icon: game.icon, folder: nil))
        }
        return list
    }
    private var gamesFolder: URL { MaxPS4Storage.documents.appendingPathComponent("Jeux", isDirectory: true) }

    var body: some View {
        VStack(spacing: 0) {
            if entries.isEmpty { empty } else { grid }
        }
        .frame(maxWidth: .infinity, maxHeight: .infinity)
        .background(LinearGradient(colors: [Color(red: 0.05, green: 0.07, blue: 0.13), .black],
                                   startPoint: .top, endPoint: .bottom))
        .navigationTitle("MaxPS4")
        .toolbar {
            ToolbarItemGroup {
                Button { showingControls = true } label: { Label("Commandes", systemImage: "keyboard") }
                    .help("Commandes au clavier et à la manette")
                Button { NSWorkspace.shared.open(gamesFolder) } label: { Label("Dossier Jeux", systemImage: "folder") }
                    .help("Ouvrir ~/Documents/MaxPS4/Jeux dans le Finder")
                Button { importing = true } label: { Label("Ajouter un jeu", systemImage: "plus") }
                    .help("Choisir le dossier d’un jeu PS4 extrait (avec eboot.bin)")
            }
        }
        .fileImporter(isPresented: $importing, allowedContentTypes: [.folder]) { result in
            switch result {
            case .success(let url):
                if MaxPS4MacLibraryView.isGame(url) { library.add(url); importError = nil }
                else { importError = "« \(url.lastPathComponent) » ne contient pas de eboot.bin : choisis le dossier du jeu extrait." }
            case .failure(let error): importError = "Sélection impossible : \(error.localizedDescription)"
            }
        }
        .sheet(isPresented: $showingControls) { MaxPS4MacControlsView() }
        .onAppear { library.scanDocuments() }
    }

    private var empty: some View {
        VStack(spacing: 16) {
            Image(systemName: "gamecontroller.fill").font(.system(size: 56)).foregroundStyle(.cyan)
            Text("Aucun jeu pour l’instant").font(.title.bold())
            Text("Ajoute le dossier d’un jeu PS4 extrait (avec eboot.bin, sce_module et sce_sys),\nou copie-le dans ~/Documents/MaxPS4/Jeux.")
                .multilineTextAlignment(.center).foregroundStyle(.secondary)
            HStack {
                Button("Ajouter un jeu…") { importing = true }.buttonStyle(.borderedProminent)
                Button("Ouvrir le dossier Jeux") { NSWorkspace.shared.open(gamesFolder) }
            }
            if let importError { Text(importError).font(.footnote).foregroundStyle(.orange) }
        }
        .padding(40)
    }

    private var grid: some View {
        ScrollView {
            if let importError {
                Text(importError).font(.footnote).foregroundStyle(.orange).padding(.top, 12)
            }
            LazyVGrid(columns: [GridItem(.adaptive(minimum: 190, maximum: 240), spacing: 24)], spacing: 24) {
                ForEach(entries) { entry in card(entry) }
            }
            .padding(28)
        }
    }

    private func card(_ entry: Entry) -> some View {
        Button {
            if let url = entry.url { play(url) }
        } label: {
            VStack(alignment: .leading, spacing: 10) {
                Group {
                    if let icon = entry.icon, let image = NSImage(contentsOf: icon) {
                        Image(nsImage: image).resizable().scaledToFill()
                    } else {
                        ZStack {
                            Color.white.opacity(0.06)
                            Image(systemName: "gamecontroller").font(.system(size: 44)).foregroundStyle(.cyan)
                        }
                    }
                }
                .frame(width: 190, height: 190).clipShape(RoundedRectangle(cornerRadius: 16))
                Text(entry.name).font(.headline).lineLimit(2)
                Text(entry.url == nil ? "Dossier introuvable" : "Jouer")
                    .font(.caption).foregroundStyle(entry.url == nil ? Color.orange : Color.cyan)
            }
            .frame(width: 190, alignment: .leading)
            .contentShape(Rectangle())
        }
        .buttonStyle(.plain)
        .disabled(entry.url == nil)
        .contextMenu {
            if let url = entry.url {
                Button("Jouer") { play(url) }
                Button("Afficher dans le Finder") { NSWorkspace.shared.activateFileViewerSelecting([url]) }
            }
            if let folder = entry.folder {
                Button("Retirer de la bibliothèque") { library.remove(folder) }
            }
        }
    }

    // A game folder holds eboot.bin, in any letter case.
    static func isGame(_ url: URL) -> Bool {
        let names = (try? FileManager.default.contentsOfDirectory(atPath: url.path)) ?? []
        return names.contains { $0.lowercased() == "eboot.bin" }
    }
}

// The keyboard layout (MaxPS4MacKeyMap) and the controller, for the player.
struct MaxPS4MacControlsView: View {
    @Environment(\.dismiss) private var dismiss
    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            Text("Commandes").font(.title2.bold())
            Text("Une manette (DualSense, DualShock 4, Xbox, MFi) connectée en Bluetooth ou en USB fonctionne directement. Au clavier, les touches sont placées comme ceci (AZERTY, avec l’équivalent QWERTY entre parenthèses) :")
                .foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true)
            Grid(alignment: .leading, horizontalSpacing: 24, verticalSpacing: 6) {
                ForEach(MaxPS4MacKeyMap.help) { row in
                    GridRow {
                        Text(row.control).bold()
                        Text(row.keys)
                    }
                }
            }
            Text("Échap ouvre le menu du jeu (pause). ⌃⌘F passe en plein écran.")
                .font(.footnote).foregroundStyle(.secondary)
            HStack { Spacer(); Button("OK") { dismiss() }.keyboardShortcut(.defaultAction) }
        }
        .padding(24)
        .frame(width: 520)
    }
}
