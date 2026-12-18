import Foundation

/// A pairing file MaxPS4 can connect with. Two formats:
/// - lockdown (`.mobiledevicepairing` / `.plist`), the file SideStore uses;
/// - RemotePairing (RPPairing, `.plist`), the file recent StikDebug uses: an
///   Ed25519 host key pair and an identifier, for the iOS 17+ RemotePairing
///   tunnel. This is the path that works on recent iOS.
/// Only checked here; idevice parses the keys when connecting. Never logged.
struct MaxPS4PairingFile: Equatable {
    enum Kind: Int32, Equatable {
        case lockdown = 0
        case remotePairing = 1
    }

    enum Failure: Error, Equatable {
        case empty
        case tooLarge
        case notPropertyList
        case missing([String])
        case invalidRemotePairing([String])

        var message: String {
            switch self {
            case .empty:
                return "Le fichier choisi est vide."
            case .tooLarge:
                return "Ce fichier est trop gros pour être un pairing file."
            case .notPropertyList:
                return "Ce fichier n’est pas un pairing file (plist illisible). Choisis le fichier RPPairing de StikDebug, ou le .mobiledevicepairing de SideStore."
            case .missing(let keys):
                return "Pairing file incomplet : il manque " + keys.joined(separator: ", ") + ". Régénère-le avec SideStore ou iloader."
            case .invalidRemotePairing(let keys):
                return "Pairing file RPPairing invalide (" + keys.joined(separator: ", ") + "). Réexporte-le depuis StikDebug, ou refais l’appairage."
            }
        }
    }

    static let maximumSize = 1_000_000
    static let dataKeys = ["DeviceCertificate", "HostCertificate", "HostPrivateKey",
                           "RootCertificate", "RootPrivateKey"]
    static let stringKeys = ["HostID", "SystemBUID", "WiFiMACAddress"]
    static let remotePairingKeys = ["public_key", "private_key", "identifier"]

    let data: Data
    let kind: Kind
    let hostID: String
    let udid: String?

    /// Checks what idevice requires, without interpreting key material.
    static func parse(_ data: Data) throws -> MaxPS4PairingFile {
        guard !data.isEmpty else { throw Failure.empty }
        guard data.count <= maximumSize else { throw Failure.tooLarge }
        guard let plist = try? PropertyListSerialization.propertyList(from: data, format: nil),
              let dictionary = plist as? [String: Any] else { throw Failure.notPropertyList }
        let isLockdown = dataKeys.contains { dictionary[$0] != nil } || dictionary["HostID"] != nil
        if !isLockdown, remotePairingKeys.contains(where: { dictionary[$0] != nil }) {
            return try parseRemotePairing(data, dictionary)
        }
        var missing: [String] = []
        for key in dataKeys {
            guard let value = dictionary[key] as? Data, !value.isEmpty else { missing.append(key); continue }
        }
        for key in stringKeys {
            guard let value = dictionary[key] as? String,
                  !value.trimmingCharacters(in: .whitespaces).isEmpty else { missing.append(key); continue }
        }
        guard missing.isEmpty else { throw Failure.missing(missing) }
        return MaxPS4PairingFile(data: data, kind: .lockdown, hostID: dictionary["HostID"] as! String,
                                 udid: dictionary["UDID"] as? String)
    }

    // Same rules as idevice's RpPairingFile::from_bytes: 32-byte Ed25519 keys.
    private static func parseRemotePairing(_ data: Data, _ dictionary: [String: Any]) throws -> MaxPS4PairingFile {
        var invalid: [String] = []
        for key in ["public_key", "private_key"] {
            guard let value = dictionary[key] as? Data, value.count == 32 else { invalid.append(key); continue }
        }
        let identifier = (dictionary["identifier"] as? String)?.trimmingCharacters(in: .whitespaces) ?? ""
        if identifier.isEmpty { invalid.append("identifier") }
        guard invalid.isEmpty else { throw Failure.invalidRemotePairing(invalid) }
        return MaxPS4PairingFile(data: data, kind: .remotePairing, hostID: identifier, udid: nil)
    }

    /// Short, non-secret label for the UI.
    var summary: String {
        if kind == .remotePairing { return "Pairing file RPPairing importé" }
        guard let udid, udid.count >= 6 else { return "Pairing file importé" }
        return "Pairing file de l’appareil …" + udid.suffix(6)
    }
}

/// The app's private copy of the pairing file: Application Support, excluded
/// from backups and invisible in Files (unlike Documents).
struct MaxPS4PairingFileStore {
    let directory: URL

    static var standard: MaxPS4PairingFileStore {
        let base = FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask)[0]
        return MaxPS4PairingFileStore(directory: base.appendingPathComponent("MaxPS4/Pairing", isDirectory: true))
    }

    var fileURL: URL { directory.appendingPathComponent("pairing.plist") }

    func load() -> MaxPS4PairingFile? {
        guard let data = try? Data(contentsOf: fileURL) else { return nil }
        return try? MaxPS4PairingFile.parse(data)
    }

    /// Validates first: an invalid file never replaces a working one.
    @discardableResult
    func save(_ data: Data) throws -> MaxPS4PairingFile {
        let file = try MaxPS4PairingFile.parse(data)
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        var options: Data.WritingOptions = [.atomic]
#if os(iOS)
        options.insert(.completeFileProtectionUntilFirstUserAuthentication)
#endif
        try data.write(to: fileURL, options: options)
        var url = fileURL
        var values = URLResourceValues()
        values.isExcludedFromBackup = true
        try? url.setResourceValues(values)
        return file
    }

    /// Reads a file picked in Files (security-scoped URL).
    @discardableResult
    func importFile(at url: URL) throws -> MaxPS4PairingFile {
#if canImport(Darwin)
        let scoped = url.startAccessingSecurityScopedResource()
        defer { if scoped { url.stopAccessingSecurityScopedResource() } }
#endif
        let values = try? url.resourceValues(forKeys: [.fileSizeKey])
        if let size = values?.fileSize, size > MaxPS4PairingFile.maximumSize {
            throw MaxPS4PairingFile.Failure.tooLarge
        }
        return try save(try Data(contentsOf: url))
    }

    func remove() {
        try? FileManager.default.removeItem(at: fileURL)
    }
}
