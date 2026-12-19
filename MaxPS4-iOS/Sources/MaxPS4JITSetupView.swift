import SwiftUI
import UniformTypeIdentifiers

/// Shown while the pairing-file activation runs: debugserver stops the whole
/// app during each round (about a second), which otherwise looks like a bug.
struct MaxPS4PairingProgressNotice: View {
    @ObservedObject private var auto = MaxPS4PairingAutoActivation.shared

    var body: some View {
        VStack(alignment: .leading, spacing: 6) {
            HStack(spacing: 8) {
                ProgressView().tint(.cyan)
                Text("Activation du JIT…").font(.subheadline.weight(.semibold))
                if let progress = auto.progress {
                    Text(verbatim: "\(progress.done)/\(progress.total)")
                        .font(.subheadline).monospacedDigit().foregroundStyle(.white.opacity(0.70))
                }
            }
            Text("MaxPS4 se fige environ une seconde à chaque étape de l’activation : c’est normal. Attends « JIT prêt ».")
                .font(.footnote).foregroundStyle(.white.opacity(0.70))
        }
        .frame(maxWidth: .infinity, alignment: .leading)
    }
}

// Verify preparation on the serial FEX queue, with a bounded native probe.
// No interpreter fallback or developer test menus are part of this screen.
// Also run by the automatic test launch (MaxPS4HomeView.autoLaunch).
struct MaxPS4JITReadiness: Sendable {
    let ready: Bool
    let detail: String
    static func check() -> Self {
#if MAXPS4_FEX_APP
        var opened: OpaquePointer?
        let status = maxps4_fex_engine_open(&opened)
        guard status == 0, let opened else { return Self(ready: false, detail: "Ouverture du moteur : \(status)") }
        defer { maxps4_fex_engine_close(opened) }
        let initialized = maxps4_fex_engine_initialize(opened)
        guard initialized == 0 else {
            let state = maxps4_jit_state()
            let error = maxps4_jit_error()
            let stage = maxps4_jit_failure_stage()
            let mach = maxps4_jit_failure_mach()
            let region = maxps4_jit_failure_region()
            let mailbox = maxps4_jit_mailbox_diagnostic()
            let liveContainer = MaxPS4StikEnvironment.isLiveContainer(environment: ProcessInfo.processInfo.environment)
            let explanation = MaxPS4JITFailureDiagnostic.explanation(initializationStatus: initialized,
                memoryState: state, isLiveContainer: liveContainer)
            return Self(ready: false, detail: "Préparation du JIT : \(initialized)\nÉtat mémoire : \(state)\nErreur mémoire : \(error)\nÉtape : \(stage)\nCode Mach : \(mach)\nRégion : \(region)\nDiagnostic mailbox : \(mailbox)\n\(explanation)")
        }
        var value: UInt64 = 0
        var backend: UInt32 = 0
        let checked = maxps4_fex_engine_probe(opened, &value, &backend)
        let ready = checked == 0 && value == 42 && backend == UInt32(MAXPS4_CPU_FEX_ARM64_JIT)
        return Self(ready: ready, detail: "Vérification du JIT : \(checked)\nBackend : \(backend)\nRésultat : \(value)")
#else
        return Self(ready: false, detail: String(localized: "Le moteur FEX n’est pas inclus dans cette version.", bundle: .maxps4))
#endif
    }
}

struct MaxPS4JITSetupView: View {
    @Environment(\.dismiss) private var dismiss
    @Environment(\.scenePhase) private var scenePhase
    @State private var checking = false
    @State private var requested = false
    @State private var ready = false
    @State private var message = String(localized: "Active le JIT avec ton pairing file, ou avec StikDebug, avant de lancer un jeu.", bundle: .maxps4)
    @State private var detail = ""
    @State private var pairing = MaxPS4PairingFileStore.standard.load()
    @State private var importing = false
    @ObservedObject private var auto = MaxPS4PairingAutoActivation.shared
    @AppStorage(MaxPS4PairingAutoActivation.enabledKey) private var autoActivation = true
    @AppStorage(MaxPS4PairingActivation.writesPerRoundKey) private var writesPerRound = MaxPS4PairingJITPlan.defaultWritesPerRound
    @AppStorage("maxps4.developer") private var developer = false
    private var activating: Bool { auto.running }

    var body: some View {
        NavigationStack {
            ZStack {
                MaxPS4Background()
                ScrollView {
                    VStack(alignment: .leading, spacing: 22) {
                        Image(systemName: ready ? "checkmark.shield.fill" : "bolt.fill")
                            .font(.system(size: 44)).foregroundStyle(ready ? Color.green : Color.cyan)
                        Text(ready ? "JIT prêt" : "Préparer le JIT")
                            .font(.system(size: 32, weight: .black, design: .rounded))
                        Text(message).foregroundStyle(.white.opacity(0.70))
                        pairingSection
                        DisclosureGroup("Configurer le PairingFile") {
                            VStack(alignment: .leading, spacing: 10) {
                                Text("Dans StikDebug, importe le même fichier d’appairage que pour SideStore. Active aussi le VPN si StikDebug le demande.")
                                Text("Reviens ici, touche « Activer avec StikDebug », puis attends la fin de son script avant de vérifier le JIT.")
                                Text("Le PairingFile est propre à ton iPhone : garde-le privé et ne le joins pas aux rapports MaxPS4.")
                            }
                            .font(.footnote)
                            .foregroundStyle(.white.opacity(0.70))
                            .padding(.top, 8)
                        }
                        .tint(.cyan)
                        if activating {
                            MaxPS4PairingProgressNotice()
                        }
                        if checking { ProgressView("Vérification de l’activation…").tint(.cyan) }
                        Button {
                            requested = true
                            detail = MaxPS4StikActivation.begin { result in detail = result; message = result }
                            message = detail
#if MAXPS4_FEX_APP
                            // Persist the PID only when this process actually has a pending JIT request.
                            if maxps4_jit_state() == 1 {
                                MaxPS4JITRequestRecord.remember(pid: getpid())
                            }
#endif
                        } label: {
                            Label("Activer avec StikDebug", systemImage: "arrow.up.right.square")
                                .frame(maxWidth: .infinity).padding(.vertical, 8)
                        }
                        .maxGlassButton().tint(.blue).disabled(checking || ready || activating)
                        .accessibilityIdentifier("maxps4.activateJIT")
                        if ready {
                            Button("Revenir au jeu") { dismiss() }.maxGlassButton().tint(.cyan)
                        } else {
                            Button("Vérifier l’activation") { verify() }.tint(.cyan).disabled(checking || activating)
                        }
                        if !detail.isEmpty {
                            DisclosureGroup("Détails de l’activation") {
                                VStack(alignment: .leading, spacing: 14) {
                                    Text(detail).font(.footnote.monospaced()).textSelection(.enabled)
                                    ShareLink(item: detail) { Label("Partager le rapport", systemImage: "square.and.arrow.up") }
                                    Button("Réinitialiser le JIT") {
                                        detail = MaxPS4StikActivation.release()
                                        message = detail; ready = false; requested = false
                                    }.disabled(checking || activating)
                                }.padding(.top, 12)
                            }.tint(.cyan)
                        }
                    }.padding(24).frame(maxWidth: .infinity, alignment: .leading)
                }
            }
            .navigationTitle("JIT et StikDebug").navigationBarTitleDisplayMode(.inline)
            .toolbar { Button("Fermer") { dismiss() } }
        }
        .preferredColorScheme(.dark)
        .fileImporter(isPresented: $importing, allowedContentTypes: [.item]) { result in
            importPairingFile(result)
        }
        .onAppear {
            if auto.running {
                message = String(localized: "Activation automatique en cours…", bundle: .maxps4)
            }
#if MAXPS4_FEX_APP
            // The previous launch's check closed MaxPS4: explain it, and leave
            // the next check to the button instead of starting it by itself.
            if auto.interruptedCheck != nil {
                message = MaxPS4PairingJITMessage.interruptedCheck()
                detail = message
                auto.clearInterruptedCheck()
            } else if maxps4_jit_state() == 2 || (maxps4_jit_state() == 1 && maxps4_jit_confirmation() == 1) {
                // Ready, or prepared by the activation at launch: check it now.
                verify()
            } else if !auto.running, let result = auto.lastResult, !result.succeeded {
                message = result.message
                detail = [result.message, result.detail].filter { !$0.isEmpty }.joined(separator: "\n")
            }
#endif
        }
        .onChange(of: auto.running) { running in
            // Same ending for the launch activation and the button.
            guard !running, let result = auto.lastResult else { return }
            message = result.message
            detail = [result.message, result.detail].filter { !$0.isEmpty }.joined(separator: "\n")
            if result.succeeded { verify() }
        }
        .onChange(of: scenePhase) { phase in
            guard phase == .active, requested else { return }
            detail = MaxPS4StikActivation.confirmation()
            verify()
        }
    }
    // Primary path: MaxPS4 enables its own JIT with the pairing file.
    // StikDebug below stays available as the fallback.
    // The pairing file is imported once and kept (Application Support): when
    // it is there, only the activation button is shown.
    @ViewBuilder private var pairingSection: some View {
        VStack(alignment: .leading, spacing: 12) {
            if let pairing {
                Label(pairing.summary, systemImage: "key.fill")
                    .font(.footnote).foregroundStyle(.white.opacity(0.70))
                Button {
                    activateWithPairingFile()
                } label: {
                    Label("Activer avec le pairing file", systemImage: "bolt.badge.checkmark")
                        .frame(maxWidth: .infinity).padding(.vertical, 8)
                }
                .maxGlassButton(prominent: true).tint(.blue)
                .disabled(!MaxPS4PairingActivation.isAvailable || checking || ready || activating)
                .accessibilityIdentifier("maxps4.activateJITPairing")
                Toggle("Activer automatiquement au lancement", isOn: $autoActivation)
                    .font(.footnote).tint(.cyan)
                if developer {
                    // Larger rounds: fewer debugserver sessions, faster if they
                    // get through; a freeze resets this at the next launch.
                    Picker("Taille des manches (test)", selection: $writesPerRound) {
                        ForEach(MaxPS4PairingJITPlan.writesPerRoundChoices, id: \.self) { size in
                            // 16,386 writes for the 512 MiB code cache.
                            Text(verbatim: "\(size) · \((16386 + size - 1) / size) manches")
                        }
                    }
                    .font(.footnote).tint(.cyan)
                    .disabled(activating)
                }
                DisclosureGroup("Changer de pairing file") {
                    HStack {
                        Button("Remplacer le pairing file…") { importing = true }
                        Spacer()
                        Button("Supprimer", role: .destructive) {
                            MaxPS4PairingFileStore.standard.remove()
                            self.pairing = nil
                        }
                    }
                    .padding(.top, 8)
                    .disabled(activating)
                }
                .font(.footnote).tint(.cyan)
            } else {
                Text("Importe ton pairing file une seule fois : MaxPS4 le garde pour les prochaines activations.")
                    .font(.footnote).foregroundStyle(.white.opacity(0.70))
                Button { importing = true } label: {
                    Label("Importer le pairing file…", systemImage: "key.fill")
                        .frame(maxWidth: .infinity).padding(.vertical, 8)
                }
                .maxGlassButton(prominent: true).tint(.blue)
                .disabled(activating || checking)
                .accessibilityIdentifier("maxps4.activateJITPairing")
            }
            if MaxPS4PairingActivation.isAvailable {
                Text("Active d’abord LocalDevVPN ou StosVPN. L’image disque développeur doit être montée (une fois, avec StikDebug ou SideStore, jusqu’au redémarrage).")
                    .font(.caption).foregroundStyle(.white.opacity(0.55))
            } else {
                Text("Cette version n’inclut pas l’activation par pairing file : utilise StikDebug.")
                    .font(.caption).foregroundStyle(.white.opacity(0.55))
            }
        }
    }
    private func importPairingFile(_ result: Result<URL, Error>) {
        switch result {
        case .success(let url):
            do {
                pairing = try MaxPS4PairingFileStore.standard.importFile(at: url)
                message = String(localized: "Pairing file importé. Il reste privé dans MaxPS4.", bundle: .maxps4)
                // Imported to be used: start the activation right away.
                if MaxPS4PairingActivation.isAvailable && !ready { activateWithPairingFile() }
            } catch let failure as MaxPS4PairingFile.Failure {
                message = failure.message
            } catch {
                message = String(localized: "Lecture du fichier impossible : \(error.localizedDescription)", bundle: .maxps4)
            }
        case .failure(let error):
            message = String(localized: "Import annulé : \(error.localizedDescription)", bundle: .maxps4)
        }
    }
    private func activateWithPairingFile() {
        guard !activating, !checking else { return }
        message = String(localized: "Connexion à debugserver… MaxPS4 se fige par moments pendant l’activation.", bundle: .maxps4)
        auto.run()
    }
    private func verify() {
        guard !checking else { return }
        checking = true
        // The check runs JIT code: if it closes MaxPS4, the next launch knows.
        MaxPS4JITInterruption.begin(MaxPS4JITInterruption.checkKey, "vérification")
        let checkStarted = DispatchTime.now().uptimeNanoseconds
        Task {
            let result = await withCheckedContinuation { continuation in
                MaxPS4FEXMetalExecution.queue.async {
                    let result = MaxPS4JITReadiness.check()
                    MaxPS4JITInterruption.end(MaxPS4JITInterruption.checkKey)
                    continuation.resume(returning: result)
                }
            }
            ready = result.ready; checking = false
            // Keep the pairing activation's detail (rounds, timings) under the check's.
            let checkTime = String(format: "Vérification du JIT : %.2f s", Double(DispatchTime.now().uptimeNanoseconds - checkStarted) / 1e9)
            var lines = [result.detail, checkTime]
            if let activation = auto.lastResult, activation.succeeded { lines.append(activation.detail) }
            detail = lines.filter { !$0.isEmpty }.joined(separator: "\n")
#if MAXPS4_FEX_APP
            // A missing in-process request explains -13 with memory state 0.
            // PID comparison is diagnostic, not proof of a particular user action.
            if !ready, let cause = MaxPS4JITRequestRecord.explain(
                state: maxps4_jit_state(),
                requestPID: MaxPS4JITRequestRecord.requestPID(),
                currentPID: getpid()
            ) {
                detail += "\n" + cause
            }
#endif
            message = ready ? String(localized: "L’activation est vérifiée. Tu peux lancer ton jeu.", bundle: .maxps4) : String(localized: "Le JIT n’est pas encore prêt. Termine l’activation dans StikDebug, puis réessaie.", bundle: .maxps4)
        }
    }
}
