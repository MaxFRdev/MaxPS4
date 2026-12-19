import Foundation
#if canImport(Security)
import Security
#endif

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
/// from backups and invisible in Files (unlike Documents). The standard store
/// also keeps a copy in the keychain (this device only), which survives the app
/// being deleted and reinstalled with a new IPA: the pairing file is imported
/// once, and restored from the keychain when the file is gone.
struct MaxPS4PairingFileStore {
    let directory: URL
    /// Keychain service of the backup copy; nil for no keychain copy (tests).
    var keychainService: String? = nil

    static var standard: MaxPS4PairingFileStore {
        let base = FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask)[0]
        return MaxPS4PairingFileStore(directory: base.appendingPathComponent("MaxPS4/Pairing", isDirectory: true),
                                      keychainService: "MaxPS4.pairingFile")
    }

    var fileURL: URL { directory.appendingPathComponent("pairing.plist") }

    func load() -> MaxPS4PairingFile? {
        if let data = try? Data(contentsOf: fileURL), let file = try? MaxPS4PairingFile.parse(data) {
            return file
        }
        // The file is gone (app reinstalled) or unreadable: use the keychain
        // copy and put the file back.
        guard let data = keychainData(), let file = try? MaxPS4PairingFile.parse(data) else { return nil }
        try? writeFile(data)
        return file
    }

    /// Validates first: an invalid file never replaces a working one.
    @discardableResult
    func save(_ data: Data) throws -> MaxPS4PairingFile {
        let file = try MaxPS4PairingFile.parse(data)
        try writeFile(data)
        storeInKeychain(data)
        return file
    }

    private func writeFile(_ data: Data) throws {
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
        removeFromKeychain()
    }

    // MARK: Keychain copy (generic password, this device only, after first unlock
    // so a launch before the screen is unlocked still finds it).

#if canImport(Security)
    private func keychainQuery(_ service: String) -> [String: Any] {
        [kSecClass as String: kSecClassGenericPassword,
         kSecAttrService as String: service,
         kSecAttrAccount as String: "pairing"]
    }

    private func keychainData() -> Data? {
        guard let service = keychainService else { return nil }
        var query = keychainQuery(service)
        query[kSecReturnData as String] = true
        query[kSecMatchLimit as String] = kSecMatchLimitOne
        var result: CFTypeRef?
        guard SecItemCopyMatching(query as CFDictionary, &result) == errSecSuccess else { return nil }
        return result as? Data
    }

    /// Best effort: the file copy is enough while the app stays installed.
    private func storeInKeychain(_ data: Data) {
        guard let service = keychainService else { return }
        let query = keychainQuery(service)
        let attributes: [String: Any] = [kSecValueData as String: data,
                                         kSecAttrAccessible as String: kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly]
        if SecItemUpdate(query as CFDictionary, attributes as CFDictionary) == errSecItemNotFound {
            SecItemAdd(query.merging(attributes) { $1 } as CFDictionary, nil)
        }
    }

    private func removeFromKeychain() {
        guard let service = keychainService else { return }
        SecItemDelete(keychainQuery(service) as CFDictionary)
    }
#else
    private func keychainData() -> Data? { nil }
    private func storeInKeychain(_ data: Data) {}
    private func removeFromKeychain() {}
#endif
}
