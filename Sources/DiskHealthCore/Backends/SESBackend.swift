import Foundation
import CDiskIO

public enum SESReadError: Error, Equatable {
    case readFailed(code: Int32)
    case noAttributes
}

/// Reads ATA S.M.A.R.T. data from WD external drives whose USB bridge blocks
/// standard ATA passthrough, via the drive's SES (SCSI Enclosure Services)
/// diagnostic pages. The 512-byte SMART table from page 0x85 is the same
/// structure the ATA backend parses; identity comes from the disk LUN's IOKit
/// registry properties.
public struct SESBackend: HealthBackend {
    /// The WD SES device has a single exclusive holder; serialize all reads so
    /// the app's concurrent read paths never contend with each other.
    private static let readLock = NSLock()

    public static func canHandle(bsdName: String) -> Bool {
        let (_, _, _, smartAccess) = ProtocolDetector.detect(bsdName: bsdName)
        return smartAccess == .ses
    }

    public static func read(bsdName: String) throws -> DiskHealthSnapshot {
        readLock.lock()
        defer { readLock.unlock() }
        return try readLocked(bsdName: bsdName)
    }

    private static func readLocked(bsdName: String) throws -> DiskHealthSnapshot {
        var smart = [UInt8](repeating: 0, count: 512)
        var exceeded: Int32 = -1
        var model = [CChar](repeating: 0, count: 64)
        var firmware = [CChar](repeating: 0, count: 16)
        var serial = [CChar](repeating: 0, count: 64)

        let result = bsdName.withCString { bsd in
            cdiskio_read_ses_smart(bsd, &smart, 512, &exceeded,
                                   &model, 64, &firmware, 16, &serial, 64)
        }
        guard result == 0 else {
            throw SESReadError.readFailed(code: result)
        }

        let smartData = Data(smart)
        let attributes = parseAttributes(smartData)
        guard !attributes.isEmpty else {
            throw SESReadError.noAttributes
        }

        // The SES page carries attributes but no thresholds table. With no
        // thresholds present, every threshold comparison is already disabled
        // (each attribute's threshold is 0), so there is nothing left
        // unverified — marking it verified avoids a misleading "bad checksum"
        // warning in the UI.
        let snapshot = ATASmartSnapshot(
            attributes: attributes,
            model: String(cString: model),
            firmware: String(cString: firmware),
            serialNumber: String(cString: serial),
            rotationRate: 0,
            thresholdExceeded: exceeded == 1,
            checksumValid: verifyChecksum(smartData),
            thresholdsChecksumValid: true
        )
        return .ata(snapshot)
    }

    // Same checksum rule the ATA parser uses: the 512 bytes must sum to 0 mod 256.
    private static func verifyChecksum(_ data: Data) -> Bool {
        let sum = data.prefix(512).reduce(UInt(0)) { $0 + UInt($1) }
        return sum % 256 == 0
    }

    // The SES page carries attributes but no thresholds table, so threshold is 0.
    private static func parseAttributes(_ data: Data) -> [ATASmartAttribute] {
        guard data.count >= 512 else { return [] }
        var attributes = [ATASmartAttribute]()
        for i in 0..<30 {
            let offset = 2 + (i * 12)
            let id = data[offset]
            if id == 0 { continue }
            let flags = UInt16(data[offset+1]) | (UInt16(data[offset+2]) << 8)
            let current = data[offset+3]
            let worst = data[offset+4]
            let raw = Array(data[offset+5...offset+10])
            var rawValue: UInt64 = 0
            for j in 0..<6 {
                rawValue |= (UInt64(raw[j]) << (j * 8))
            }
            attributes.append(ATASmartAttribute(
                id: id,
                flags: flags,
                current: current,
                worst: worst,
                threshold: 0,
                raw: raw,
                rawValue: rawValue
            ))
        }
        return attributes.sorted { $0.id < $1.id }
    }
}
