import Foundation

/// A lockdown pairing record (`.mobiledevicepairing` / `.plist`), the file
/// SideStore and StikDebug import. Only checked here; idevice parses the
/// certificates and keys when connecting. Never logged, never shared.
struct MaxPS4PairingFile: Equatable {
    enum Failure: Error, Equatable {
        case empty
        case tooLarge
        case notPropertyList
        case remotePairing
        case missing([String])

        var message: String {
            switch self {
            case .empty:
                return "Le fichier choisi est vide."
            case .tooLarge:
                return "Ce fichier est trop gros pour être un pairing file."
            case .notPropertyList:
                return "Ce fichier n’est pas un pairing file (plist illisible). Choisis le fichier .mobiledevicepairing ou .plist utilisé par SideStore."
            case .remotePairing:
                return "Ce fichier est un appairage RemotePairing (RPPairing). MaxPS4 a besoin du pairing file lockdown classique, celui de SideStore (.mobiledevicepairing)."
            case .missing(let keys):
                return "Pairing file incomplet : il manque " + keys.joined(separator: ", ") + ". Régénère-le avec SideStore ou iloader."
            }
        }
    }

    static let maximumSize = 1_000_000
    static let dataKeys = ["DeviceCertificate", "HostCertificate", "HostPrivateKey",
                           "RootCertificate", "RootPrivateKey"]
    static let stringKeys = ["HostID", "SystemBUID", "WiFiMACAddress"]

    let data: Data
    let hostID: String
    let udid: String?

    /// Checks what idevice requires, without interpreting key material.
    static func parse(_ data: Data) throws -> MaxPS4PairingFile {
        guard !data.isEmpty else { throw Failure.empty }
        guard data.count <= maximumSize else { throw Failure.tooLarge }
        guard let plist = try? PropertyListSerialization.propertyList(from: data, format: nil),
              let dictionary = plist as? [String: Any] else { throw Failure.notPropertyList }
        let isLockdown = dataKeys.contains { dictionary[$0] != nil } || dictionary["HostID"] != nil
        if !isLockdown, dictionary["public_key"] != nil || dictionary["private_key"] != nil
            || dictionary["remote_unlock_host_key"] != nil || dictionary["identifier"] != nil {
            throw Failure.remotePairing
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
        return MaxPS4PairingFile(data: data, hostID: dictionary["HostID"] as! String,
                                 udid: dictionary["UDID"] as? String)
    }

    /// Short, non-secret label for the UI: the device UDID's last characters.
    var summary: String {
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
