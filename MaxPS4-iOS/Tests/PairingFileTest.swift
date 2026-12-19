import Foundation

// Pairing file reading/validation and private storage, off device.
@main
struct PairingFileTest {
    static func plist(_ dictionary: [String: Any], format: PropertyListSerialization.PropertyListFormat = .xml) -> Data {
        try! PropertyListSerialization.data(fromPropertyList: dictionary, format: format, options: 0)
    }

    static func complete() -> [String: Any] {
        let pem = Data("-----BEGIN CERTIFICATE-----\nAAAA\n-----END CERTIFICATE-----\n".utf8)
        let key = Data("-----BEGIN RSA PRIVATE KEY-----\nAAAA\n-----END RSA PRIVATE KEY-----\n".utf8)
        return ["DeviceCertificate": pem, "HostCertificate": pem, "RootCertificate": pem,
                "HostPrivateKey": key, "RootPrivateKey": key,
                "HostID": "6C4D1D4F-0000-4000-8000-000000000001",
                "SystemBUID": "30B1A9A1-0000-4000-8000-000000000002",
                "WiFiMACAddress": "aa:bb:cc:dd:ee:ff",
                "UDID": "00008130-001A2B3C4D5E6F70",
                "EscrowBag": Data([1, 2, 3])]
    }

    static func failure(_ data: Data) -> MaxPS4PairingFile.Failure? {
        do { _ = try MaxPS4PairingFile.parse(data); return nil }
        catch let failure as MaxPS4PairingFile.Failure { return failure }
        catch { preconditionFailure("unexpected \(error)") }
    }

    static func main() {
        // Valid XML and binary plists (SideStore writes XML; others binary).
        for format in [PropertyListSerialization.PropertyListFormat.xml, .binary] {
            let file = try! MaxPS4PairingFile.parse(plist(complete(), format: format))
            precondition(file.hostID == "6C4D1D4F-0000-4000-8000-000000000001")
            precondition(file.udid == "00008130-001A2B3C4D5E6F70")
            precondition(file.summary.hasSuffix("5E6F70") && !file.summary.contains("00008130"))
        }
        // UDID and EscrowBag are optional, as in idevice.
        var minimal = complete(); minimal["UDID"] = nil; minimal["EscrowBag"] = nil
        let anonymous = try! MaxPS4PairingFile.parse(plist(minimal))
        precondition(anonymous.udid == nil && anonymous.summary == "Pairing file importé")

        precondition(failure(Data()) == .empty)
        precondition(failure(Data(repeating: 0x20, count: MaxPS4PairingFile.maximumSize + 1)) == .tooLarge)
        precondition(failure(Data("not a plist".utf8)) == .notPropertyList)
        let array = try! PropertyListSerialization.data(fromPropertyList: ["a", "b"], format: .xml, options: 0)
        precondition(failure(array) == .notPropertyList)
        // RemotePairing (RPPairing) files, as recent StikDebug writes them.
        let rpKeys: [String: Any] = ["public_key": Data(repeating: 1, count: 32),
                                     "private_key": Data(repeating: 2, count: 32),
                                     "identifier": "8F2C1E7A-0000-4000-8000-000000000003",
                                     "alt_irk": Data(repeating: 3, count: 16)]
        for format in [PropertyListSerialization.PropertyListFormat.xml, .binary] {
            let rp = try! MaxPS4PairingFile.parse(plist(rpKeys, format: format))
            precondition(rp.kind == .remotePairing && rp.kind.rawValue == 1 && rp.udid == nil)
            precondition(rp.summary.contains("RPPairing"))
        }
        precondition(try! MaxPS4PairingFile.parse(plist(complete())).kind == .lockdown)
        var shortKey = rpKeys; shortKey["public_key"] = Data([1, 2, 3])
        precondition(failure(plist(shortKey)) == .invalidRemotePairing(["public_key"]))
        var noIdentifier = rpKeys; noIdentifier["identifier"] = nil; noIdentifier["private_key"] = "text"
        precondition(failure(plist(noIdentifier)) == .invalidRemotePairing(["private_key", "identifier"]))
        precondition(MaxPS4PairingFile.Failure.invalidRemotePairing(["identifier"]).message.contains("StikDebug"))
        // Missing keys are listed; empty values and wrong types count as missing.
        var broken = complete()
        broken["HostPrivateKey"] = nil
        broken["RootCertificate"] = Data()
        broken["SystemBUID"] = 42
        broken["WiFiMACAddress"] = "  "
        guard case .missing(let keys)? = failure(plist(broken)) else { preconditionFailure("missing keys") }
        precondition(keys == ["HostPrivateKey", "RootCertificate", "SystemBUID", "WiFiMACAddress"], "\(keys)")
        precondition(MaxPS4PairingFile.Failure.missing(keys).message.contains("HostPrivateKey"))

        // Storage: valid file saved, invalid file never replaces it, removal.
        let root = FileManager.default.temporaryDirectory.appendingPathComponent("maxps4-pairing-\(getpid())")
        defer { try? FileManager.default.removeItem(at: root) }
        let store = MaxPS4PairingFileStore(directory: root.appendingPathComponent("Pairing"))
        precondition(store.load() == nil)
        let valid = plist(complete())
        let saved = try! store.save(valid)
        precondition(store.load() == saved && store.load()?.data == valid)
        do { try store.save(Data("junk".utf8)); preconditionFailure("junk saved") }
        catch { precondition(store.load()?.data == valid) }
        // Import goes through the same validation (plain file URL here).
        let picked = root.appendingPathComponent("ALTPairingFile.mobiledevicepairing")
        var renamed = complete(); renamed["HostID"] = "OTHER-HOST"
        try! plist(renamed).write(to: picked)
        precondition(try! store.importFile(at: picked).hostID == "OTHER-HOST")
        precondition(store.load()?.hostID == "OTHER-HOST")
        store.remove()
        precondition(store.load() == nil)

        // Keychain copy: after the file is gone (app reinstalled), load()
        // restores it. Skipped where this test process has no usable keychain.
        let service = "MaxPS4.pairingFile.test.\(getpid())"
        let kept = MaxPS4PairingFileStore(directory: root.appendingPathComponent("Kept"), keychainService: service)
        let keptFile = try! kept.save(valid)
        try? FileManager.default.removeItem(at: kept.fileURL)
        if let restored = kept.load() {
            precondition(restored == keptFile && FileManager.default.fileExists(atPath: kept.fileURL.path))
            kept.remove()
            precondition(kept.load() == nil) // Removal clears both copies.
            print("PASS pairing file keychain copy restored after the file was deleted")
        } else {
            kept.remove()
            print("SKIP pairing file keychain copy: no keychain for this process")
        }
        // A store without keychain never restores a deleted file.
        try! store.save(valid)
        try? FileManager.default.removeItem(at: store.fileURL)
        precondition(store.load() == nil)
        print("PASS pairing file: XML/binary lockdown and RPPairing files accepted, garbage/incomplete/invalid RPPairing refused with clear messages, private store keeps the last valid file")
    }
}
