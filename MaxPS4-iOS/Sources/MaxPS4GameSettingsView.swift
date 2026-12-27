import SwiftUI

// Réglages › Jeux: the games' options (once in the pause menu), read by every
// game. The per-game copies games kept before ("<key>.<game ID>") are dropped
// once, so a game played before follows these too.
struct MaxPS4GameSettingsSection: View {
    @AppStorage("maxps4.display.scaling") private var scaling = "fit"
    @AppStorage("maxps4.video.height") private var outputHeight = 1080
    @AppStorage("maxps4.video.unlockedRate") private var unlockedRate = false
    @AppStorage("maxps4.pad.stickDpad") private var stickAsDpad = true
    @AppStorage("maxps4.touch.rightStick") private var rightStickShown = true
    @AppStorage("maxps4.pad.mode") private var padMode = MaxPS4PadMode.solo.rawValue
    @AppStorage("maxps4.touch.scale") private var touchScale = 1.0
    @AppStorage("maxps4.touch.opacity") private var touchOpacity = 0.85
    @AppStorage("maxps4.metal.nativeTextures") private var nativeTextures = true
    @AppStorage("maxps4.fex.tso") private var tso = true
    @AppStorage("maxps4.display.fpsCounter") private var fpsCounter = false
    @AppStorage("maxps4.touch.haptics") private var touchHaptics = true
    @AppStorage("maxps4.fex.profile") private var profiling = false
    @AppStorage("maxps4.metal.frameTiming") private var frameTiming = false
    @AppStorage("maxps4.developer") private var developer = false
    @AppStorage("maxps4.settings.gameCopiesDropped") private var copiesDropped = false

    static let perGameKeys = ["maxps4.display.scaling", "maxps4.video.height", "maxps4.pad.stickDpad", "maxps4.touch.rightStick",
                              "maxps4.pad.mode", "maxps4.pad.localMultiplayer", "maxps4.touch.scale", "maxps4.touch.opacity",
                              "maxps4.metal.nativeTextures", "maxps4.fex.tso"]

    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            Label("Jeux", systemImage: "gamecontroller").font(.headline)
            Text("Les options de tous les jeux, appliquées au prochain lancement d’un jeu.")
                .font(.footnote).foregroundStyle(.white.opacity(0.6))
            Picker("Affichage", selection: $scaling) {
                Text("Ajuster").tag("fit")
                Text("Remplir").tag("fill")
                Text("Étirer").tag("stretch")
            }.pickerStyle(.segmented)
            Picker("Résolution du jeu", selection: $outputHeight) {
                Text("1080p").tag(1080)
                Text("720p").tag(720)
            }.pickerStyle(.segmented)
            Toggle("Débloquer 60 images/s", isOn: $unlockedRate)
            Text("Pour les jeux limités à 30 images/s par la PS4. Certains jeux peuvent alors tourner trop vite.")
                .font(.footnote).foregroundStyle(.white.opacity(0.6))
            Toggle("Afficher les images par seconde", isOn: $fpsCounter)
            Divider().overlay(.white.opacity(0.08))
            Text("Commandes").font(.subheadline.weight(.semibold))
            Toggle("Stick gauche comme croix directionnelle", isOn: $stickAsDpad)
            Toggle("Stick droit tactile", isOn: $rightStickShown)
            Toggle("Vibrations des touches", isOn: $touchHaptics)
            Picker("Joueurs", selection: $padMode) {
                Text("Solo").tag(MaxPS4PadMode.solo.rawValue)
                Text("2 manettes").tag(MaxPS4PadMode.twoControllers.rawValue)
                Text("Manette + tactile").tag(MaxPS4PadMode.hybrid.rawValue)
            }.pickerStyle(.segmented)
            Text("Taille des commandes tactiles")
            Slider(value: $touchScale, in: 0.7...1.5)
            Text("Opacité des commandes tactiles")
            Slider(value: $touchOpacity, in: 0.25...1)
            if developer {
                Divider().overlay(.white.opacity(0.08))
                Toggle("Textures Metal natives (expérimental)", isOn: $nativeTextures)
                Toggle("Ordre mémoire x86 (TSO)", isOn: $tso)
                Toggle("Profileur processeur/GPU (diagnostic)", isOn: $profiling)
                Toggle("Mesures de régularité Metal (diagnostic)", isOn: $frameTiming)
            }
        }
        .font(.subheadline).tint(.cyan)
        .padding(18).frame(maxWidth: .infinity, alignment: .leading)
        .maxGlass(RoundedRectangle(cornerRadius: 22), fallback: 0.055)
        .onAppear { if !copiesDropped { Self.dropGameCopies(); copiesDropped = true } }
    }

    // Removes every game's own copy of the per-game options.
    static func dropGameCopies(_ defaults: UserDefaults = .standard) {
        for key in defaults.dictionaryRepresentation().keys where perGameKeys.contains(where: { key.hasPrefix($0 + ".") }) {
            defaults.removeObject(forKey: key)
        }
    }
}
