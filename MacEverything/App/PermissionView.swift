import SwiftUI

struct PermissionView: View {
    @State private var accessState: DiskAccessState = .unknown
    @State private var hasCheckedAccess = false

    var body: some View {
        VStack(spacing: 0) {
            if accessState == .restricted {
                HStack {
                    Image(systemName: "exclamationmark.triangle.fill")
                        .foregroundColor(.yellow)
                    Text(L10n.tr("Some protected folders are inaccessible. If Full Disk Access is enabled, quit and reopen MacEverything."))
                        .font(.caption)
                    Spacer()
                    Button(L10n.tr("Check again")) { checkAccess() }
                        .font(.caption)
                    Button(L10n.tr("Open Settings")) {
                        openPrivacySettings()
                    }
                    .font(.caption)
                    .buttonStyle(.bordered)
                }
                .padding(8)
                .background(Color.yellow.opacity(0.15))
            }
        }
        .task {
            checkAccess()
            while !Task.isCancelled && accessState != .available {
                do { try await Task.sleep(for: .seconds(3)) }
                catch { return }
                checkAccess()
            }
        }
        .onReceive(NotificationCenter.default.publisher(for: NSApplication.didBecomeActiveNotification)) { _ in
            checkAccess()
        }
    }

    private func checkAccess() {
        let checkedState = DiskAccessProbe.check()
        if !hasCheckedAccess || checkedState != accessState {
            AppLogger.info("Permissions", "Protected file access: \(checkedState); app: \(Bundle.main.bundleURL.path)")
        }
        accessState = checkedState
        hasCheckedAccess = true
    }

    private func openPrivacySettings() {
        if let url = URL(string: "x-apple.systempreferences:com.apple.preference.security?Privacy_AllFiles") {
            NSWorkspace.shared.open(url)
        }
    }
}
