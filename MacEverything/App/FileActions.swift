import AppKit

@MainActor
enum FileActions {
    static func showError(_ operation: String, paths: [String], error: Error? = nil) {
        let alert = NSAlert()
        alert.alertStyle = .warning
        alert.messageText = operation
        let names = paths.prefix(5).joined(separator: "\n")
        let detail = error?.localizedDescription ?? L10n.tr("The file may have moved or access may be restricted.")
        alert.informativeText = names + "\n\n" + detail
        alert.addButton(withTitle: L10n.tr("OK"))
        alert.runModal()
    }

    static func open(_ url: URL, application: Bool = false) {
        if application {
            NSWorkspace.shared.openApplication(at: url, configuration: NSWorkspace.OpenConfiguration()) { _, error in
                if let error {
                    Task { @MainActor in
                        showError(L10n.tr("Could not open file"), paths: [url.path], error: error)
                    }
                }
            }
        } else if !NSWorkspace.shared.open(url) {
            showError(L10n.tr("Could not open file"), paths: [url.path])
        }
    }

    /// Report a batch failure once while preserving successfully trashed files.
    static func trash(_ urls: [URL]) -> Set<String> {
        var removed = Set<String>(), failed: [String] = []
        var firstError: Error?
        for url in urls {
            do {
                try FileManager.default.trashItem(at: url, resultingItemURL: nil)
                removed.insert(url.path)
            } catch {
                failed.append(url.path)
                firstError = firstError ?? error
            }
        }
        if !failed.isEmpty {
            showError(L10n.tr("Could not move %d files to Trash", failed.count), paths: failed, error: firstError)
        }
        return removed
    }

    static func openTerminal(at path: String) {
        let process = Process()
        process.executableURL = URL(fileURLWithPath: "/usr/bin/open")
        process.arguments = ["-a", "Terminal", path]
        process.terminationHandler = { finished in
            if finished.terminationStatus != 0 {
                Task { @MainActor in
                    showError(L10n.tr("Could not open Terminal"), paths: [path])
                }
            }
        }
        do { try process.run() }
        catch { showError(L10n.tr("Could not open Terminal"), paths: [path], error: error) }
    }
}
