import Foundation
import Network

/// Finds the port of the iPhone's own RemotePairing service
/// (`_remotepairing._tcp`), which a RPPairing file connects to through the
/// loopback VPN. The port is advertised with Bonjour; when the browse finds
/// nothing in time (no local-network permission, or inside LiveContainer whose
/// Info.plist does not list the service), the usual port is used.
final class MaxPS4RemotePairingPort {
    struct Resolution: Sendable {
        let port: UInt16
        let source: String
    }

    private let queue = DispatchQueue(label: "maxps4.remotePairingPort")
    private let done = DispatchSemaphore(value: 0)
    private var browser: NWBrowser?
    private var connection: NWConnection?
    private var chosenIsLoopback = false
    private var port: UInt16?
    private var finished = false

    /// Blocking, at most `timeout` seconds: call off the main thread.
    static func resolve(timeout: TimeInterval = 4) -> Resolution {
        let finder = MaxPS4RemotePairingPort()
        finder.queue.async { finder.start() }
        _ = finder.done.wait(timeout: .now() + timeout)
        return finder.queue.sync {
            finder.finish()
            if let port = finder.port { return Resolution(port: port, source: "Bonjour") }
            return Resolution(port: MaxPS4PairingJITPlan.remotePairingFallbackPort, source: "par défaut")
        }
    }

    private func start() {
        let parameters = NWParameters.tcp
        parameters.includePeerToPeer = true
        let browser = NWBrowser(for: .bonjour(type: "_remotepairing._tcp", domain: "local."), using: parameters)
        self.browser = browser
        browser.browseResultsChangedHandler = { [weak self] results, _ in
            self?.consider(results, parameters: parameters)
        }
        browser.stateUpdateHandler = { [weak self] state in
            if case .failed = state { self?.finish() }
        }
        browser.start(queue: queue)
    }

    // Prefer the service seen on the loopback interface: that is this iPhone.
    private func consider(_ results: Set<NWBrowser.Result>, parameters: NWParameters) {
        guard !finished else { return }
        let services = results.filter { if case .service = $0.endpoint { return true } else { return false } }
        let loopback = services.first { $0.interfaces.contains { $0.name.hasPrefix("lo") } }
        guard let chosen = loopback ?? services.first else { return }
        let isLoopback = loopback != nil
        if connection != nil && (chosenIsLoopback || !isLoopback) { return }
        chosenIsLoopback = isLoopback
        connection?.cancel()
        let connection = NWConnection(to: chosen.endpoint, using: parameters)
        self.connection = connection
        connection.stateUpdateHandler = { [weak self, weak connection] state in
            guard let self, let connection, self.connection === connection else { return }
            switch state {
            case .ready, .waiting: self.record(connection)
            case .failed: self.finish()
            default: break
            }
        }
        connection.start(queue: queue)
    }

    private func record(_ connection: NWConnection) {
        guard !finished, case .hostPort(_, let port)? = connection.currentPath?.remoteEndpoint,
              port.rawValue != 0 else { return }
        self.port = port.rawValue
        finish()
    }

    private func finish() {
        guard !finished else { return }
        finished = true
        browser?.cancel()
        connection?.cancel()
        done.signal()
    }
}
