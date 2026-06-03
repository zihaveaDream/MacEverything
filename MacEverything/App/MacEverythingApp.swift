import SwiftUI

@main
struct MacEverythingApp: App {
    @NSApplicationDelegateAdaptor(AppDelegate.self) var appDelegate
    @StateObject private var appSettings = AppSettings.shared
    @StateObject private var searchOptions = SearchOptions.shared

    var body: some Scene {
        WindowGroup("MacEverything", id: "search") {
            TabbedSearchView()
        }
        .windowStyle(.titleBar)
        .defaultSize(width: 800, height: 600)
        .commands {
            CommandGroup(replacing: .newItem) {
                Button(L10n.tr("New Search")) {
                    appDelegate.newSearchWindow()
                }
                .keyboardShortcut("n", modifiers: [.command])
            }

            CommandMenu(Text(L10n.tr("Search"))) {
                Button(L10n.tr("New Search")) {
                    appDelegate.newSearchWindow()
                }

                Divider()

                // Keyboard shortcuts (⌘T, ⌘W) are handled by the local key
                // monitor in TabbedSearchView — the single source of truth,
                // scoped to its own window. Menu items are for discoverability
                // only and must NOT carry .keyboardShortcut to avoid double-fire.
                Button(L10n.tr("New Tab") + "\t⌘T") {
                    NotificationCenter.default.post(name: .newSearchTab, object: nil)
                }
                Button(L10n.tr("Close Tab") + "\t⌘W") {
                    NotificationCenter.default.post(name: .closeSearchTab, object: nil)
                }

                Divider()

                Toggle(L10n.tr("Regex"), isOn: $searchOptions.isRegex)
                    .keyboardShortcut("r", modifiers: [.command])
                Toggle(L10n.tr("Case Sensitive"), isOn: $searchOptions.isCaseSensitive)
                    .keyboardShortcut("i", modifiers: [.command])
                Toggle(L10n.tr("Whole Word"), isOn: $searchOptions.isWholeWord)
                    .keyboardShortcut("b", modifiers: [.command])
                Toggle(L10n.tr("Match Filename"), isOn: $searchOptions.isMatchFilename)
                    .keyboardShortcut("u", modifiers: [.command])

                Divider()

                Button(L10n.tr("Copy Path")) {
                    NotificationCenter.default.post(name: .copySelectedPath, object: nil)
                }
                .keyboardShortcut("c", modifiers: [.command, .shift])

                Divider()

                Button(L10n.tr("Find in Results")) {
                    NotificationCenter.default.post(name: .toggleFindbar, object: nil)
                }
                .keyboardShortcut("f", modifiers: [.command])
            }

            CommandGroup(after: .toolbar) {
                Toggle(L10n.tr("Preview Panel"), isOn: $appSettings.showPreviewPanel)
                    .keyboardShortcut("p", modifiers: [.option])
                Toggle(L10n.tr("Hide Dock Icon"), isOn: $appSettings.hideDockIcon)

                Divider()

                Button(L10n.tr("Zoom In")) {
                    appSettings.viewZoomLevel = min(AppSettings.maxZoom, appSettings.viewZoomLevel + AppSettings.zoomStep)
                }
                .keyboardShortcut("=", modifiers: [.command])
                Button(L10n.tr("Zoom In")) {
                    appSettings.viewZoomLevel = min(AppSettings.maxZoom, appSettings.viewZoomLevel + AppSettings.zoomStep)
                }
                .keyboardShortcut("+", modifiers: [.command])

                Button(L10n.tr("Zoom Out")) {
                    appSettings.viewZoomLevel = max(AppSettings.minZoom, appSettings.viewZoomLevel - AppSettings.zoomStep)
                }
                .keyboardShortcut("-", modifiers: [.command])

                Button(L10n.tr("Reset Zoom")) {
                    appSettings.viewZoomLevel = 1.0
                }
                .keyboardShortcut("0", modifiers: [.command])
            }

            CommandGroup(replacing: .help) {
                Button(L10n.tr("Search Syntax Help")) {
                    SearchSyntaxHelpWindowController.shared.showWindow()
                }
                .keyboardShortcut("/", modifiers: [.command, .shift])

                Button(L10n.tr("Regular Expression Help")) {
                    RegexHelpWindowController.shared.showWindow()
                }
            }

            CommandGroup(after: .appSettings) {
                Button(L10n.tr("Rebuild Index")) {
                    NotificationCenter.default.post(name: .rebuildIndex, object: nil)
                }
                .keyboardShortcut("r", modifiers: [.command, .shift])

                Button(L10n.tr("Shortcut Settings...")) {
                    ShortcutSettingsWindowController.shared.showWindow()
                }
                .keyboardShortcut(",", modifiers: [.command])

                Button(L10n.tr("Settings...")) {
                    GeneralSettingsWindowController.shared.showWindow()
                }

                Divider()

                Menu(L10n.tr("MCP Integration")) {
                    ForEach(MCPClient.allCases, id: \.self) { client in
                        Toggle(client.displayName, isOn: Binding(
                            get: { MCPConfigManager.isEnabled(for: client) },
                            set: { MCPConfigManager.setEnabled($0, for: client) }
                        ))
                    }
                }
            }
        }
    }
}

extension Notification.Name {
    static let rebuildIndex = Notification.Name("rebuildIndex")
    static let rebuildContentIndex = Notification.Name("rebuildContentIndex")
    static let clearContentIndex = Notification.Name("clearContentIndex")
    static let searchServiceDidRefresh = Notification.Name("searchServiceDidRefresh")
    static let newSearchTab = Notification.Name("newSearchTab")
    static let closeSearchTab = Notification.Name("closeSearchTab")
    static let tabSearchTextChanged = Notification.Name("tabSearchTextChanged")
    static let copySelectedPath = Notification.Name("copySelectedPath")
    static let toggleFindbar = Notification.Name("toggleFindbar")
}

// MARK: - Tab environment

private struct TabIDKey: EnvironmentKey {
    static let defaultValue: UUID? = nil
}

extension EnvironmentValues {
    var tabID: UUID? {
        get { self[TabIDKey.self] }
        set { self[TabIDKey.self] = newValue }
    }
}

// MARK: - In-window tabs

/// One in-window query tab. The `id` is stable for the lifetime of the tab so
/// its `ContentView` (and that view's own `SearchViewModel`) is kept alive
/// across tab switches.
struct TabItem: Identifiable, Equatable {
    let id = UUID()
    var title: String
}

/// Container that hosts a row of tabs, each backed by its own live
/// `ContentView` instance. All tabs' `ContentView`s stay in the view tree
/// simultaneously (stacked, only the selected one visible/interactive) so that
/// switching tabs never recreates a `ContentView` and never loses its search
/// text or results. The cost is that every tab's `SearchViewModel` is resident
/// in memory at once; this is the expected and accepted tradeoff. The shared
/// index lives in `SearchServiceModel.shared`, so multiple viewModels are safe.
struct TabbedSearchView: View {
    @State private var tabs: [TabItem] = [TabItem(title: L10n.tr("New Tab"))]
    @State private var selectedTabID: UUID?
    @State private var hostWindow: NSWindow?

    var body: some View {
        VStack(spacing: 0) {
            // Bridge to the underlying NSWindow + per-window key handling. Zero
            // sized so it never affects layout.
            TabKeyMonitor(
                hostWindow: $hostWindow,
                isSingleTab: { tabs.count <= 1 },
                onNewTab: addTab,
                onCloseCurrentTab: closeSelectedTab,
                onSelectIndex: selectTab(at:),
                onCycle: cycleTab(forward:)
            )
            .frame(width: 0, height: 0)

            TabBarView(
                tabs: tabs,
                selectedTabID: selectedTabID,
                onSelect: { selectedTabID = $0 },
                onClose: closeTab(id:),
                onCloseOthers: closeOtherTabs(keeping:),
                onCloseToRight: closeTabsToRight(of:),
                onMove: moveTab(id:before:),
                onAdd: addTab
            )

            Divider()

            // Keep-alive stack: every tab's ContentView is built once (stable
            // .id) and remains in the tree. We hide non-selected tabs rather
            // than removing them, so their state survives switching.
            ZStack {
                ForEach(tabs) { tab in
                    ContentView()
                        .environment(\.tabID, tab.id)
                        .id(tab.id)
                        .opacity(tab.id == selectedTabID ? 1 : 0)
                        .allowsHitTesting(tab.id == selectedTabID)
                        .zIndex(tab.id == selectedTabID ? 1 : 0)
                }
            }
        }
        .frame(minWidth: 600, minHeight: 400)
        .onAppear {
            if selectedTabID == nil { selectedTabID = tabs.first?.id }
        }
        // Menu-driven tab commands. Only the key window's container should act,
        // so each container ignores the notification unless it hosts the key
        // window. The local key monitor handles keyboard shortcuts directly.
        .onReceive(NotificationCenter.default.publisher(for: .newSearchTab)) { _ in
            guard isKeyWindow else { return }
            addTab()
        }
        .onReceive(NotificationCenter.default.publisher(for: .closeSearchTab)) { _ in
            guard isKeyWindow else { return }
            if tabs.count <= 1 {
                hostWindow?.performClose(nil)
            } else {
                closeSelectedTab()
            }
        }
        .onReceive(NotificationCenter.default.publisher(for: .tabSearchTextChanged)) { notification in
            guard let userInfo = notification.userInfo,
                  let tabID = userInfo["tabID"] as? UUID,
                  let searchText = userInfo["searchText"] as? String else { return }
            guard let index = tabs.firstIndex(where: { $0.id == tabID }) else { return }
            let newTitle = searchText.trimmingCharacters(in: .whitespacesAndNewlines)
            tabs[index].title = newTitle.isEmpty
                ? L10n.tr("New Tab")
                : (newTitle.count > 24 ? String(newTitle.prefix(24)) + "..." : newTitle)
        }
    }

    private var isKeyWindow: Bool {
        guard let hostWindow else { return false }
        return hostWindow.isKeyWindow
    }

    private func addTab() {
        let tab = TabItem(title: L10n.tr("New Tab"))
        tabs.append(tab)
        selectedTabID = tab.id
    }

    private func closeSelectedTab() {
        guard let selectedTabID else { return }
        closeTab(id: selectedTabID)
    }

    private func closeTab(id: UUID) {
        guard let index = tabs.firstIndex(where: { $0.id == id }) else { return }
        // When the very last tab is closed, fall back to closing the window so
        // the behavior matches a standard browser/Finder.
        guard tabs.count > 1 else {
            hostWindow?.performClose(nil)
            return
        }
        let wasSelected = (selectedTabID == id)
        tabs.remove(at: index)
        if wasSelected {
            let newIndex = min(index, tabs.count - 1)
            selectedTabID = tabs[newIndex].id
        }
    }

    private func moveTab(id draggedID: UUID, before targetID: UUID) {
        guard let fromIndex = tabs.firstIndex(where: { $0.id == draggedID }),
              let toIndex = tabs.firstIndex(where: { $0.id == targetID }),
              fromIndex != toIndex else { return }
        let tab = tabs.remove(at: fromIndex)
        let insertAt = fromIndex < toIndex ? toIndex - 1 : toIndex
        tabs.insert(tab, at: insertAt)
    }

    private func closeOtherTabs(keeping id: UUID) {
        tabs.removeAll { $0.id != id }
        selectedTabID = id
    }

    private func closeTabsToRight(of id: UUID) {
        guard let index = tabs.firstIndex(where: { $0.id == id }) else { return }
        tabs.removeSubrange((index + 1)...)
        if let selected = selectedTabID, !tabs.contains(where: { $0.id == selected }) {
            selectedTabID = id
        }
    }

    private func selectTab(at index: Int) {
        guard tabs.indices.contains(index) else { return }
        selectedTabID = tabs[index].id
    }

    private func cycleTab(forward: Bool) {
        guard tabs.count > 1,
              let current = selectedTabID,
              let currentIndex = tabs.firstIndex(where: { $0.id == current }) else { return }
        let count = tabs.count
        let nextIndex = forward
            ? (currentIndex + 1) % count
            : (currentIndex - 1 + count) % count
        selectedTabID = tabs[nextIndex].id
    }
}

/// Safari/Finder-style tab strip drawn with system colors.
private struct TabBarView: View {
    let tabs: [TabItem]
    let selectedTabID: UUID?
    let onSelect: (UUID) -> Void
    let onClose: (UUID) -> Void
    let onCloseOthers: (UUID) -> Void
    let onCloseToRight: (UUID) -> Void
    let onMove: (UUID, UUID) -> Void
    let onAdd: () -> Void

    @State private var dropTargetID: UUID?

    var body: some View {
        HStack(spacing: 0) {
            ForEach(tabs) { tab in
                let tabIndex = tabs.firstIndex(where: { $0.id == tab.id }) ?? 0
                TabBarItem(
                    title: tab.title,
                    isSelected: tab.id == selectedTabID,
                    showClose: tabs.count > 1,
                    onSelect: { onSelect(tab.id) },
                    onClose: { onClose(tab.id) }
                )
                .overlay(alignment: .leading) {
                    if dropTargetID == tab.id {
                        Rectangle().fill(Color.accentColor).frame(width: 2)
                    }
                }
                .draggable(tab.id.uuidString) {
                    Text(tab.title)
                        .font(.system(size: 11))
                        .padding(4)
                        .background(Color(nsColor: .controlBackgroundColor))
                }
                .dropDestination(for: String.self) { items, _ in
                    dropTargetID = nil
                    guard let raw = items.first,
                          let draggedID = UUID(uuidString: raw),
                          draggedID != tab.id else { return false }
                    onMove(draggedID, tab.id)
                    return true
                } isTargeted: { targeted in
                    dropTargetID = targeted ? tab.id : (dropTargetID == tab.id ? nil : dropTargetID)
                }
                .contextMenu {
                    Button(L10n.tr("Close Tab")) { onClose(tab.id) }
                    Button(L10n.tr("Close Other Tabs")) { onCloseOthers(tab.id) }
                        .disabled(tabs.count <= 1)
                    Button(L10n.tr("Close Tabs to the Right")) { onCloseToRight(tab.id) }
                        .disabled(tabIndex >= tabs.count - 1)
                    Divider()
                    Button(L10n.tr("New Tab")) { onAdd() }
                }
                Rectangle()
                    .fill(Color(nsColor: .separatorColor).opacity(0.5))
                    .frame(width: 1, height: 18)
            }

            Button(action: onAdd) {
                Image(systemName: "plus")
                    .font(.system(size: 12, weight: .medium))
                    .foregroundColor(.secondary)
                    .frame(width: 28, height: 28)
                    .contentShape(Rectangle())
            }
            .buttonStyle(.plain)
            .help(L10n.tr("New Tab"))
            .accessibilityLabel(L10n.tr("New Tab"))

            Spacer(minLength: 0)
        }
        .frame(height: 30)
        .background(Color(nsColor: .controlBackgroundColor))
    }
}

private struct TabBarItem: View {
    let title: String
    let isSelected: Bool
    let showClose: Bool
    let onSelect: () -> Void
    let onClose: () -> Void

    @State private var isHovering = false

    var body: some View {
        HStack(spacing: 6) {
            Text(title)
                .font(.system(size: 12))
                .foregroundColor(isSelected ? .primary : .secondary)
                .lineLimit(1)

            if showClose {
                Button(action: onClose) {
                    Image(systemName: "xmark")
                        .font(.system(size: 9, weight: .bold))
                        .foregroundColor(.secondary)
                        .frame(width: 16, height: 16)
                        .background(
                            Circle()
                                .fill(isHovering ? Color(nsColor: .separatorColor) : Color.clear)
                        )
                        .contentShape(Rectangle())
                }
                .buttonStyle(.plain)
                .help(L10n.tr("Close Tab"))
                .accessibilityLabel(L10n.tr("Close Tab"))
            }
        }
        .padding(.horizontal, 10)
        .frame(height: 30)
        .frame(minWidth: 90, maxWidth: 180)
        .background(isSelected ? Color(nsColor: .windowBackgroundColor) : Color.clear)
        .contentShape(Rectangle())
        .onTapGesture(perform: onSelect)
        .onHover { isHovering = $0 }
    }
}

/// Installs a window-scoped local key monitor for the tab shortcuts. Scoping by
/// `event.window === hostWindow` ensures only the focused container reacts, so
/// other open windows are never affected. The monitor runs before menu
/// key-equivalent dispatch, so it is the single source of truth for these keys.
private struct TabKeyMonitor: NSViewRepresentable {
    @Binding var hostWindow: NSWindow?
    let isSingleTab: () -> Bool
    let onNewTab: () -> Void
    let onCloseCurrentTab: () -> Void
    let onSelectIndex: (Int) -> Void
    let onCycle: (Bool) -> Void

    func makeCoordinator() -> Coordinator {
        Coordinator(
            isSingleTab: isSingleTab,
            onNewTab: onNewTab,
            onCloseCurrentTab: onCloseCurrentTab,
            onSelectIndex: onSelectIndex,
            onCycle: onCycle
        )
    }

    func makeNSView(context: Context) -> NSView {
        let view = NSView(frame: .zero)
        context.coordinator.start(for: view) { window in
            DispatchQueue.main.async { hostWindow = window }
        }
        return view
    }

    func updateNSView(_ nsView: NSView, context: Context) {
        // Keep the closures fresh so they capture current tab state.
        context.coordinator.isSingleTab = isSingleTab
        context.coordinator.onNewTab = onNewTab
        context.coordinator.onCloseCurrentTab = onCloseCurrentTab
        context.coordinator.onSelectIndex = onSelectIndex
        context.coordinator.onCycle = onCycle
        if let window = nsView.window, context.coordinator.window !== window {
            context.coordinator.window = window
            DispatchQueue.main.async { hostWindow = window }
        }
    }

    static func dismantleNSView(_ nsView: NSView, coordinator: Coordinator) {
        coordinator.stop()
    }

    final class Coordinator {
        var isSingleTab: () -> Bool
        var onNewTab: () -> Void
        var onCloseCurrentTab: () -> Void
        var onSelectIndex: (Int) -> Void
        var onCycle: (Bool) -> Void

        weak var window: NSWindow?
        private var monitor: Any?

        init(
            isSingleTab: @escaping () -> Bool,
            onNewTab: @escaping () -> Void,
            onCloseCurrentTab: @escaping () -> Void,
            onSelectIndex: @escaping (Int) -> Void,
            onCycle: @escaping (Bool) -> Void
        ) {
            self.isSingleTab = isSingleTab
            self.onNewTab = onNewTab
            self.onCloseCurrentTab = onCloseCurrentTab
            self.onSelectIndex = onSelectIndex
            self.onCycle = onCycle
        }

        func start(for view: NSView, onWindow: @escaping (NSWindow) -> Void) {
            DispatchQueue.main.async { [weak self, weak view] in
                if let window = view?.window {
                    self?.window = window
                    onWindow(window)
                }
            }
            guard monitor == nil else { return }
            monitor = NSEvent.addLocalMonitorForEvents(matching: .keyDown) { [weak self] event in
                self?.handle(event) ?? event
            }
        }

        func stop() {
            if let monitor {
                NSEvent.removeMonitor(monitor)
                self.monitor = nil
            }
        }

        /// Returns nil to swallow the event, or the event to let it propagate.
        private func handle(_ event: NSEvent) -> NSEvent? {
            // Only react for our own window, and only when it is key.
            guard let window, event.window === window, window.isKeyWindow else {
                return event
            }

            let flags = event.modifierFlags.intersection(.deviceIndependentFlagsMask)
            let command: NSEvent.ModifierFlags = .command
            let control: NSEvent.ModifierFlags = .control

            // Ctrl+Tab / Ctrl+Shift+Tab: cycle tabs. Tab is keyCode 48.
            if event.keyCode == 48, flags.contains(control), !flags.contains(command) {
                onCycle(!flags.contains(.shift))
                return nil
            }

            guard flags == command, let chars = event.charactersIgnoringModifiers else {
                return event
            }

            switch chars {
            case "t":
                onNewTab()
                return nil
            case "w":
                if isSingleTab() {
                    window.performClose(nil)
                } else {
                    onCloseCurrentTab()
                }
                return nil
            case "1", "2", "3", "4", "5", "6", "7", "8", "9":
                if let n = Int(chars) {
                    onSelectIndex(n - 1)
                    return nil
                }
                return event
            default:
                return event
            }
        }
    }
}

@MainActor
class GeneralSettingsWindowController: NSObject, NSWindowDelegate {
    static let shared = GeneralSettingsWindowController()
    private var window: NSWindow?

    func showWindow() {
        if let existing = window, existing.isVisible {
            existing.makeKeyAndOrderFront(nil)
            return
        }

        let settingsView = GeneralSettingsView()
        let hostingController = NSHostingController(rootView: settingsView)
        let win = NSWindow(contentViewController: hostingController)
        win.title = L10n.tr("Settings")
        win.styleMask = [.titled, .closable, .resizable]
        win.minSize = NSSize(width: 620, height: 520)
        win.delegate = self
        win.center()
        win.makeKeyAndOrderFront(nil)
        window = win
    }

    func windowWillClose(_ notification: Notification) {
        window = nil
    }
}

@MainActor
class ShortcutSettingsWindowController: NSObject, NSWindowDelegate {
    static let shared = ShortcutSettingsWindowController()
    private var window: NSWindow?

    func showWindow() {
        if let existing = window, existing.isVisible {
            existing.makeKeyAndOrderFront(nil)
            return
        }

        let settingsView = ShortcutSettingsView()
        let hostingController = NSHostingController(rootView: settingsView)
        let win = NSWindow(contentViewController: hostingController)
        win.title = L10n.tr("Shortcut Settings")
        win.styleMask = [.titled, .closable]
        win.delegate = self
        win.center()
        win.makeKeyAndOrderFront(nil)
        window = win
    }

    func windowWillClose(_ notification: Notification) {
        window = nil
    }
}

@MainActor
class ContentSettingsWindowController: NSObject, NSWindowDelegate {
    static let shared = ContentSettingsWindowController()
    private var window: NSWindow?

    func showWindow() {
        if let existing = window, existing.isVisible {
            existing.makeKeyAndOrderFront(nil)
            return
        }

        let settingsView = ContentSettingsView()
        let hostingController = NSHostingController(rootView: settingsView)
        let win = NSWindow(contentViewController: hostingController)
        win.title = L10n.tr("Content Settings")
        win.styleMask = [.titled, .closable, .resizable]
        win.minSize = NSSize(width: 420, height: 440)
        win.delegate = self
        win.center()
        win.makeKeyAndOrderFront(nil)
        window = win
    }

    func windowWillClose(_ notification: Notification) {
        window = nil
    }
}

@MainActor
class SearchSyntaxHelpWindowController: NSObject, NSWindowDelegate {
    static let shared = SearchSyntaxHelpWindowController()
    private var window: NSWindow?

    func showWindow() {
        if let existing = window, existing.isVisible {
            existing.makeKeyAndOrderFront(nil)
            return
        }

        let helpView = SearchSyntaxHelpView()
        let hostingController = NSHostingController(rootView: helpView)
        let win = NSWindow(contentViewController: hostingController)
        win.title = L10n.tr("Search Syntax Help")
        win.styleMask = [.titled, .closable, .resizable]
        win.setContentSize(NSSize(width: 580, height: 720))
        win.minSize = NSSize(width: 450, height: 400)
        win.delegate = self
        win.center()
        win.makeKeyAndOrderFront(nil)
        window = win
    }

    func windowWillClose(_ notification: Notification) {
        window = nil
    }
}

@MainActor
class RegexHelpWindowController: NSObject, NSWindowDelegate {
    static let shared = RegexHelpWindowController()
    private static let firstUseKey = "help.regex.firstUseShown"
    private var window: NSWindow?

    func showFirstUseIfNeeded() {
        guard !UserDefaults.standard.bool(forKey: Self.firstUseKey) else { return }
        UserDefaults.standard.set(true, forKey: Self.firstUseKey)
        showWindow()
    }

    func showWindow() {
        if let existing = window, existing.isVisible {
            existing.makeKeyAndOrderFront(nil)
            return
        }

        let helpView = RegexHelpView()
        let hostingController = NSHostingController(rootView: helpView)
        let win = NSWindow(contentViewController: hostingController)
        win.title = L10n.tr("Regular Expression Help")
        win.styleMask = [.titled, .closable, .resizable]
        win.setContentSize(NSSize(width: 620, height: 640))
        win.minSize = NSSize(width: 480, height: 360)
        win.delegate = self
        win.center()
        win.makeKeyAndOrderFront(nil)
        window = win
    }

    func windowWillClose(_ notification: Notification) {
        window = nil
    }
}
