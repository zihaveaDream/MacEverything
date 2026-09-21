import Foundation
#if canImport(Darwin)
import Darwin
#else
import Glibc
#endif

@main
struct DiskAccessTests {
    static func main() {
        let cases: [([Int32], DiskAccessState)] = [
            ([0], .available),
            ([ENOENT, 0], .available),
            ([EACCES, 0], .available),
            ([EPERM, 0], .available),
            ([EPERM, EACCES], .restricted),
            ([ENOENT, EPERM], .restricted),
            ([EACCES, ENOENT], .restricted),
            ([ENOENT, ENOENT], .unknown),
            ([ENOTDIR, ENOENT], .unknown),
            ([EIO, EMFILE], .unknown)
        ]
        for (errors, expected) in cases {
            var calls = 0
            let actual = DiskAccessProbe.check(homeDirectory: "/fixture") { path in
                precondition(path.hasSuffix("com.apple.TCC/TCC.db"))
                precondition(calls < errors.count, "Stop probing once access succeeds")
                defer { calls += 1 }
                return errors[calls]
            }
            precondition(actual == expected, "Unexpected permission result for \(errors)")
        }
        // Every call reevaluates access, including revocation and later grants.
        for error: Int32 in [0, EPERM, 0] {
            let state = DiskAccessProbe.check { _ in error }
            precondition(state == (error == 0 ? .available : .restricted))
        }
        print("Disk access: 13 checks passed")
    }
}
