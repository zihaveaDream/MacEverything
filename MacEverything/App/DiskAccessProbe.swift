import Foundation
#if canImport(Darwin)
import Darwin
#else
import Glibc
#endif

enum DiskAccessState: Equatable {
    case available
    case restricted
    case unknown
}

enum DiskAccessProbe {
    // macOS exposes no public Full Disk Access status API. Actually opening a
    // protected file tests this process, whereas access()/isReadableFile can
    // disagree with TCC. No database contents are read or interpreted.
    static func check(homeDirectory: String = NSHomeDirectory(),
                      openError: (String) -> Int32 = probeFile) -> DiskAccessState {
        let paths = [
            homeDirectory + "/Library/Application Support/com.apple.TCC/TCC.db",
            "/Library/Application Support/com.apple.TCC/TCC.db"
        ]
        var denied = false
        for path in paths {
            let error = openError(path)
            if error == 0 { return .available }
            if error == EACCES || error == EPERM { denied = true }
        }
        // A missing file or unrelated I/O failure is not a permission denial.
        return denied ? .restricted : .unknown
    }

    private static func probeFile(_ path: String) -> Int32 {
        let fd = open(path, O_RDONLY | O_CLOEXEC)
        guard fd >= 0 else { return errno }
        close(fd)
        return 0
    }
}
