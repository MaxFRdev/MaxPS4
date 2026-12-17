import Foundation

/// Process facts used by the JIT screens. Kept independent of UIKit so the
/// LiveContainer behavior is regression tested.
enum MaxPS4JITEnvironment {
    static func isLiveContainer(environment: [String: String]) -> Bool {
        environment["LC_HOME_PATH"] != nil
    }
}

enum MaxPS4JITFailureDiagnostic {
    static func explanation(initializationStatus: Int32, memoryState: Int32,
                            isLiveContainer: Bool) -> String {
        guard initializationStatus == -13 else { return "" }
        if memoryState == 0 {
            let host = isLiveContainer
                ? " Dans LiveContainer, la signature de LiveContainer doit contenir get-task-allow ; activer Use LiveContainer's Bundle ID."
                : " Utiliser « Activer avec le pairing file » dans ce processus MaxPS4."
            return "Acces JIT refuse (EACCES); aucune session memoire JIT active." + host + " Ce code ne confirme pas la cause exacte du refus."
        }
        return "Acces JIT refuse (EACCES). Consulter l'etat de session, la mailbox et l'etape ci-dessus; aucune autorisation iOS n'a ete contournee."
    }
}
