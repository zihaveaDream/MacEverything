import Cocoa
import ServiceManagement
import Combine
import SwiftUI

@MainActor
class AppDelegate: NSObject, NSApplicationDelegate, NSMenuDelegate, NSWindowDelegate {
    private var hotkeyManager: HotkeyManager?
    private var statusItem: NSStatusItem?
    private var launchAtLoginItem: NSMenuItem?
    private var hideDockItem: NSMenuItem?
    private var mcpMenuItems: [MCPClient: NSMenuItem] = [:]
    private(set) var activeSearchWindow: NSWindow?
    private var auxiliarySearchWindows: [NSWindow] = []
    private var settingsSink: AnyCancellable?
    private var tabShortcutMonitor: Any?

    func applicationWillFinishLaunching(_ notification: Notification) {
        NSWindow.allowsAutomaticWindowTabbing = false
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        MacSearchBridge.initializeLogger()
        applyDockVisibility()
        settingsSink = AppSettings.shared.$hideDockIcon
            .removeDuplicates()
            .sink { [weak self] _ in
                self?.applyDockVisibility()
            }

        let shouldMinimize = Self.shouldStartMinimized()

        // Delay by one frame to let SwiftUI create the window
        DispatchQueue.main.async { [weak self] in
            self?.activeSearchWindow = self?.frontmostSearchWindow()
            self?.activeSearchWindow.map { SearchWindowSupport.configure($0, searchText: "") }
            if shouldMinimize {
                self?.activeSearchWindow?.orderOut(nil)
                NSApp.hide(nil)
            }
        }
        hotkeyManager = HotkeyManager()
        hotkeyManager?.register()
        installTabShortcutMonitor()
        setupStatusBar()
        DispatchQueue.main.async { [weak self] in
            self?.redirectCloseWindowMenuItems()
        }
    }

    func applicationDidBecomeActive(_ notification: Notification) {
        redirectCloseWindowMenuItems()
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool {
        return false
    }

    func applicationShouldTerminate(_ sender: NSApplication) -> NSApplication.TerminateReply {
        DispatchQueue.global(qos: .userInitiated).async {
            MacSearchBridge.shared().prepareForTermination()
            DispatchQueue.main.async {
                NSApp.reply(toApplicationShouldTerminate: true)
            }
        }
        return .terminateLater
    }

    func applicationWillTerminate(_ notification: Notification) {
        // Safety net: shutdown is idempotent (compare_exchange_strong guard)
        MacSearchBridge.shared().prepareForTermination()
    }

    // MARK: - Status Bar

    private func setupStatusBar() {
        statusItem = NSStatusBar.system.statusItem(withLength: NSStatusItem.squareLength)
        if let button = statusItem?.button {
            button.image = Self.makeStatusBarIcon()
        }

        let menu = NSMenu()
        menu.delegate = self
        menu.addItem(NSMenuItem(title: L10n.tr("Show MacEverything"), action: #selector(toggleWindow), keyEquivalent: ""))
        menu.addItem(NSMenuItem(title: L10n.tr("New Search"), action: #selector(newSearchWindow), keyEquivalent: ""))
        menu.addItem(.separator())
        menu.addItem(NSMenuItem(title: L10n.tr("Settings..."), action: #selector(openSettings), keyEquivalent: ""))
        menu.addItem(NSMenuItem(title: L10n.tr("Rebuild Index"), action: #selector(rebuildIndex), keyEquivalent: ""))
        menu.addItem(NSMenuItem(title: L10n.tr("Shortcut Settings..."), action: #selector(openShortcutSettings), keyEquivalent: ""))
        menu.addItem(NSMenuItem(title: L10n.tr("Search Syntax Help..."), action: #selector(openSearchSyntaxHelp), keyEquivalent: ""))
        menu.addItem(NSMenuItem(title: L10n.tr("Regular Expression Help..."), action: #selector(openRegexHelp), keyEquivalent: ""))

        let mcpSubmenu = NSMenu(title: L10n.tr("MCP Integration"))
        for client in MCPClient.allCases {
            let item = NSMenuItem(title: client.displayName, action: #selector(toggleMCPClient(_:)), keyEquivalent: "")
            item.representedObject = client
            mcpMenuItems[client] = item
            mcpSubmenu.addItem(item)
        }
        let mcpItem = NSMenuItem(title: L10n.tr("MCP Integration"), action: nil, keyEquivalent: "")
        mcpItem.submenu = mcpSubmenu
        menu.addItem(mcpItem)

        menu.addItem(.separator())
        let loginItem = NSMenuItem(title: L10n.tr("Launch at Login"), action: #selector(toggleLaunchAtLogin), keyEquivalent: "")
        launchAtLoginItem = loginItem
        menu.addItem(loginItem)
        let hideDockMenuItem = NSMenuItem(title: L10n.tr("Hide Dock Icon"), action: #selector(toggleHideDockIcon), keyEquivalent: "")
        hideDockItem = hideDockMenuItem
        menu.addItem(hideDockMenuItem)
        menu.addItem(.separator())
        menu.addItem(NSMenuItem(title: L10n.tr("Quit MacEverything"), action: #selector(quitApp), keyEquivalent: "q"))
        statusItem?.menu = menu
    }

    private static func makeStatusBarIcon() -> NSImage {
        if let assetImage = NSImage(named: "StatusBarIcon") {
            assetImage.size = NSSize(width: 18, height: 18)
            assetImage.isTemplate = true
            return assetImage
        }

        let size = NSSize(width: 18, height: 18)
        let image = NSImage(size: size, flipped: false) { _ in
            NSColor.black.setStroke()

            let lens = NSBezierPath(ovalIn: NSRect(x: 5.0, y: 5.5, width: 11.0, height: 11.0))
            lens.lineWidth = 2.0
            lens.stroke()

            let handle = NSBezierPath()
            handle.move(to: NSPoint(x: 6.2, y: 6.2))
            handle.line(to: NSPoint(x: 2.0, y: 2.0))
            handle.lineWidth = 2.2
            handle.lineCapStyle = .round
            handle.stroke()

            return true
        }
        image.isTemplate = true
        return image
    }

    // MARK: - Search Tab Shortcuts

    private func installTabShortcutMonitor() {
        guard tabShortcutMonitor == nil else { return }
        tabShortcutMonitor = NSEvent.addLocalMonitorForEvents(matching: .keyDown) { [weak self] event in
            self?.handleTabShortcut(event) ?? event
        }
    }

    private func handleTabShortcut(_ event: NSEvent) -> NSEvent? {
        let flags = event.modifierFlags.intersection(.deviceIndependentFlagsMask)
        guard flags == .command,
              let chars = event.charactersIgnoringModifiers?.lowercased(),
              chars == "t" || chars == "w" else {
            return event
        }

        let targetWindow = event.window ?? NSApp.keyWindow ?? NSApp.mainWindow
        guard let targetWindow,
              SearchWindowSupport.isSearchWindow(targetWindow),
              targetWindow.isKeyWindow else {
            return event
        }

        activeSearchWindow = targetWindow
        NotificationCenter.default.post(
            name: chars == "t" ? .newSearchTab : .closeSearchTab,
            object: nil
        )
        return nil
    }

    private func redirectCloseWindowMenuItems() {
        guard let mainMenu = NSApp.mainMenu else { return }
        redirectCloseWindowMenuItems(in: mainMenu)
    }

    private func redirectCloseWindowMenuItems(in menu: NSMenu) {
        for item in menu.items {
            if item.keyEquivalent.lowercased() == "w" {
                let flags = item.keyEquivalentModifierMask.intersection(.deviceIndependentFlagsMask)
                if flags == .command {
                    item.target = self
                    item.action = #selector(handleCommandWMenuItem(_:))
                }
            }
            if let submenu = item.submenu {
                redirectCloseWindowMenuItems(in: submenu)
            }
        }
    }

    @objc private func handleCommandWMenuItem(_ sender: NSMenuItem) {
        guard let keyWindow = NSApp.keyWindow else { return }
        if SearchWindowSupport.isSearchWindow(keyWindow) {
            activeSearchWindow = keyWindow
            NotificationCenter.default.post(name: .closeSearchTab, object: nil)
        } else {
            keyWindow.performClose(sender)
        }
    }

    // MARK: - NSMenuDelegate

    func menuWillOpen(_ menu: NSMenu) {
        activeSearchWindow = frontmostSearchWindow() ?? activeSearchWindow
        if let item = menu.items.first {
            let isVisible = activeSearchWindow?.isVisible ?? false
            item.title = isVisible ? L10n.tr("Hide MacEverything") : L10n.tr("Show MacEverything")
        }
        launchAtLoginItem?.state = SMAppService.mainApp.status == .enabled ? .on : .off
        hideDockItem?.state = isDockIconHidden ? .on : .off
        for (client, item) in mcpMenuItems {
            item.state = MCPConfigManager.isEnabled(for: client) ? .on : .off
        }
    }

    // MARK: - Menu Actions

    @objc private func toggleWindow() {
        activeSearchWindow = frontmostSearchWindow() ?? activeSearchWindow
        if let window = activeSearchWindow, window.isVisible {
            NSApp.hide(nil)
        } else {
            NSApp.activate(ignoringOtherApps: true)
            if let window = activeSearchWindow {
                window.makeKeyAndOrderFront(nil)
            } else {
                newSearchWindow()
            }
        }
    }

    @objc func newSearchWindow() {
        NSApp.activate(ignoringOtherApps: true)
        let hostingController = NSHostingController(rootView: TabbedSearchView())
        let win = NSWindow(contentViewController: hostingController)
        win.styleMask = NSWindow.StyleMask([.titled, .closable, .miniaturizable, .resizable])
        win.setContentSize(NSSize(width: 800, height: 600))
        win.minSize = NSSize(width: 600, height: 400)
        win.delegate = self
        SearchWindowSupport.configure(win, searchText: "")
        win.center()
        win.makeKeyAndOrderFront(nil)
        auxiliarySearchWindows.append(win)
        activeSearchWindow = win
    }

    func windowWillClose(_ notification: Notification) {
        guard let window = notification.object as? NSWindow else { return }
        auxiliarySearchWindows.removeAll { $0 === window }
        if activeSearchWindow === window {
            activeSearchWindow = frontmostSearchWindow()
        }
    }

    func windowShouldClose(_ sender: NSWindow) -> Bool {
        if SearchWindowSupport.isSearchWindow(sender) {
            activeSearchWindow = sender
            return false
        }
        return true
    }

    @objc private func rebuildIndex() {
        NSApp.activate(ignoringOtherApps: true)
        activeSearchWindow?.makeKeyAndOrderFront(nil)
        NotificationCenter.default.post(name: .rebuildIndex, object: nil)
    }

    @objc private func openShortcutSettings() {
        NSApp.activate(ignoringOtherApps: true)
        ShortcutSettingsWindowController.shared.showWindow()
    }

    @objc private func openSettings() {
        NSApp.activate(ignoringOtherApps: true)
        GeneralSettingsWindowController.shared.showWindow()
    }

    @objc private func openSearchSyntaxHelp() {
        NSApp.activate(ignoringOtherApps: true)
        SearchSyntaxHelpWindowController.shared.showWindow()
    }

    @objc private func openRegexHelp() {
        NSApp.activate(ignoringOtherApps: true)
        Task { @MainActor in
            RegexHelpWindowController.shared.showWindow()
        }
    }

    @objc private func toggleMCPClient(_ sender: NSMenuItem) {
        guard let client = sender.representedObject as? MCPClient else { return }
        let currentlyEnabled = MCPConfigManager.isEnabled(for: client)
        MCPConfigManager.setEnabled(!currentlyEnabled, for: client)
        sender.state = !currentlyEnabled ? .on : .off
    }

    @objc private func toggleLaunchAtLogin() {
        do {
            if SMAppService.mainApp.status == .enabled {
                try SMAppService.mainApp.unregister()
            } else {
                try SMAppService.mainApp.register()
            }
        } catch {
            AppLogger.error("App", "Failed to toggle launch at login: \(error)")
        }
    }

    @MainActor
    @objc func toggleHideDockIcon() {
        AppSettings.shared.hideDockIcon = !isDockIconHidden
        applyDockVisibility()
    }

    @objc private func quitApp() {
        NSApp.terminate(nil)
    }

    @MainActor
    private func applyDockVisibility() {
        let policy: NSApplication.ActivationPolicy = AppSettings.shared.hideDockIcon ? .accessory : .regular
        if NSApp.activationPolicy() != policy {
            NSApp.setActivationPolicy(policy)
        }
    }

    private var isDockIconHidden: Bool {
        NSApp.activationPolicy() == .accessory || NSApp.activationPolicy() == .prohibited
    }

    private func frontmostSearchWindow() -> NSWindow? {
        NSApp.orderedWindows.first { window in
            SearchWindowSupport.isSearchWindow(window)
        }
    }

    // MARK: - Launch Mode Detection

    private static func shouldStartMinimized() -> Bool {
        if CommandLine.arguments.contains("--minimized") {
            return true
        }
        if let event = NSAppleEventManager.shared().currentAppleEvent,
           event.eventID == kAEOpenApplication,
           event.paramDescriptor(forKeyword: keyAEPropData)?.stringValue == "com.apple.loginwindow" {
            return true
        }
        return false
    }
}

@MainActor
enum SearchWindowSupport {
    static let windowIdentifier = NSUserInterfaceItemIdentifier("MacEverything.searchWindow")
    private static let centeredTitleIdentifier = NSUserInterfaceItemIdentifier("MacEverything.centeredTitle")
    static let appTitle: String = {
        guard let version = (Bundle.main.object(forInfoDictionaryKey: "CFBundleShortVersionString") as? String)?
            .trimmingCharacters(in: .whitespacesAndNewlines), !version.isEmpty else {
            return "MacEverything"
        }
        return "MacEverything v\(version)"
    }()

    static func isSearchWindow(_ window: NSWindow) -> Bool {
        window.identifier == windowIdentifier ||
        window.title == appTitle ||
        window.title.hasSuffix(" - \(appTitle)") ||
        window.title == "MacEverything" ||
        window.title.hasSuffix(" - MacEverything")
    }

    static func configure(_ window: NSWindow, searchText: String) {
        window.identifier = windowIdentifier
        window.tabbingMode = .disallowed
        window.styleMask.insert(.closable)
        window.standardWindowButton(.closeButton)?.isHidden = false
        window.standardWindowButton(.closeButton)?.isEnabled = true
        window.titleVisibility = .hidden
        window.title = title(for: searchText)
        if let appDelegate = NSApp.delegate as? AppDelegate {
            window.delegate = appDelegate
        }
        installCenteredTitle(in: window)
    }

    private static func installCenteredTitle(in window: NSWindow) {
        guard let titlebarView = window.standardWindowButton(.closeButton)?.superview else {
            DispatchQueue.main.async {
                installCenteredTitle(in: window)
            }
            return
        }

        if let existing = titlebarView.subviews.first(where: { $0.identifier == centeredTitleIdentifier }) as? NSTextField {
            existing.stringValue = appTitle
            return
        }

        let label = NSTextField(labelWithString: appTitle)
        label.identifier = centeredTitleIdentifier
        label.alignment = .center
        label.font = NSFont.systemFont(ofSize: NSFont.systemFontSize, weight: .semibold)
        label.lineBreakMode = .byTruncatingTail
        label.translatesAutoresizingMaskIntoConstraints = false
        label.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)

        titlebarView.addSubview(label)
        NSLayoutConstraint.activate([
            label.centerXAnchor.constraint(equalTo: titlebarView.centerXAnchor),
            label.centerYAnchor.constraint(equalTo: titlebarView.centerYAnchor),
            label.widthAnchor.constraint(lessThanOrEqualTo: titlebarView.widthAnchor, multiplier: 0.5)
        ])
    }

    private static func title(for searchText: String) -> String {
        let compact = searchText
            .split(whereSeparator: { $0.isWhitespace || $0.isNewline })
            .joined(separator: " ")
            .trimmingCharacters(in: .whitespacesAndNewlines)

        guard !compact.isEmpty else { return appTitle }

        let maxTitleKeywordLength = 18
        let keyword = compact.count > maxTitleKeywordLength
            ? String(compact.prefix(maxTitleKeywordLength)) + "..."
            : compact
        return "\(keyword) - \(appTitle)"
    }
}
