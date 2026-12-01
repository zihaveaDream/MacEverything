import SwiftUI
import AppKit
import Quartz
import UniformTypeIdentifiers

/// Shared icon cache to avoid repeated NSWorkspace.shared.icon(forFile:) calls.
/// - App bundles (type=5): cached by full path (each app has a unique icon)
/// - Regular files (type=1): cached by file extension (same ext → same icon)
/// - Directories/symlinks/other: cached by type (one icon per type)
final class FileIconCache {
    static let shared = FileIconCache()
    private let cache = NSCache<NSString, NSImage>()

    private init() {
        cache.countLimit = 500
    }

    func icon(for item: FileItem) -> NSImage {
        if !item.online {
            let offlineKey = "offline:\(item.type):\(item.fileExtension)" as NSString
            if let cached = cache.object(forKey: offlineKey) { return cached }
            let contentType: UTType = item.type == 2 ? .folder :
                (UTType(filenameExtension: item.fileExtension) ?? .item)
            let icon = NSWorkspace.shared.icon(for: contentType)
            cache.setObject(icon, forKey: offlineKey)
            return icon
        }
        // Detect app bundles by name suffix (handles both type=5 and legacy type=2)
        let isApp = item.name.hasSuffix(".app")

        let key: String
        if isApp {
            // App bundles — unique icon per app
            key = "app:" + item.databaseID + ":" + item.fullPath
        } else if item.type == 1 {
            // Regular file — same icon per extension
            let ext = (item.name as NSString).pathExtension.lowercased()
            key = "ext:" + (ext.isEmpty ? "__no_ext__" : ext)
        } else {
            // Dir, symlink, other — one icon per type
            key = "type:\(item.type)"
        }

        let nsKey = key as NSString
        if let cached = cache.object(forKey: nsKey) {
            return cached
        }

        let contentType: UTType = item.type == 2 ? .folder : (UTType(filenameExtension: item.fileExtension) ?? .item)
        let source = isApp ? NSWorkspace.shared.icon(forFile: item.fullPath) : NSWorkspace.shared.icon(for: contentType)
        let nsImage = (source.copy() as? NSImage) ?? source
        nsImage.size = NSSize(width: 24, height: 24)
        cache.setObject(nsImage, forKey: nsKey)
        return nsImage
    }

    func icon(forPath path: String) -> NSImage {
        let ext = (path as NSString).pathExtension.lowercased()
        let key = "ext:" + (ext.isEmpty ? "__no_ext__" : ext) as NSString
        if let cached = cache.object(forKey: key) {
            return cached
        }
        let source = NSWorkspace.shared.icon(for: UTType(filenameExtension: ext) ?? .item)
        let nsImage = (source.copy() as? NSImage) ?? source
        nsImage.size = NSSize(width: 24, height: 24)
        cache.setObject(nsImage, forKey: key)
        return nsImage
    }
}

struct ResultRow: View {
    let item: FileItem
    let hints: [HighlightHint]
    let isSelected: Bool
    let requestedRename: Bool
    /// The current multi-selection, computed once per render by the parent and
    /// passed in. Previously each row recomputed this O(n) filter on every
    /// selection change, which caused a click stutter.
    let selectedItems: [FileItem]
    let onSelect: (_ extending: Bool, _ toggling: Bool) -> Void
    var onRenameComplete: (() -> Void)?
    var onRenameSuccess: ((_ oldID: String, _ newName: String) -> Void)?
    var onDeleteItems: ((_ ids: [String]) -> Void)?
    @ObservedObject private var settings = AppSettings.shared
    @EnvironmentObject private var columnLayout: ResultColumnLayout
    @State private var isHovered = false
    @State private var localRenaming = false
    @State private var editingName = ""
    @State private var lastSelectTime: Date?
    @State private var lastClickTime: Date?
    @State private var renameError: String?
    @State private var showRenameError = false
    @State private var accessDateText: String?
    @State private var creationDateText: String?

    // Approximate point sizes for semantic fonts, scaled by the zoom factor.
    private static let subheadlinePointSize: CGFloat = 13

    private var zoom: CGFloat { CGFloat(settings.viewZoomLevel) }
    private var secondaryFont: Font { .system(size: Self.subheadlinePointSize * zoom) }

    var body: some View {
        let dense = settings.resultDensity == .compact
        rowContent(dense: dense)
            .frame(height: (dense ? 28 : 38) * zoom)
            .accessibilityIdentifier("resultRow")
    }

    private func rowContent(dense: Bool) -> some View {
        let highlighted = highlightCrossMatches(
            path: item.path, name: item.name, hints: hints,
            nameFont: secondaryFont, nameColor: .primary,
            pathFont: secondaryFont, pathColor: .secondary)
        let iconSize = (dense ? 18 : 22) * zoom

        return HStack(spacing: ResultColumnLayout.columnSpacing) {
            ForEach(columnLayout.visibleColumns(settings)) { column in
                cell(for: column, highlighted: highlighted, iconSize: iconSize)
                    .frame(width: columnLayout.width(column, zoom: zoom), alignment: column.alignment)
            }
        }
        .padding(.vertical, (dense ? 2 : 5) * zoom)
        .padding(.horizontal, ResultColumnLayout.rowHorizontalPadding)
        .task(id: lazyDateTaskID) {
            loadLazyDatesIfNeeded()
        }
        .background(
            RoundedRectangle(cornerRadius: 6)
                .fill(rowBackground)
        )
        .contentShape(Rectangle())
        .onHover { hovering in
            isHovered = hovering
        }
        .contextMenu {
            let actionItems = contextActionItems
            if !item.online {
                Text(L10n.tr("%@ · Offline", item.databaseName))
                Divider()
            }
            Button(L10n.tr("Open")) { openFile(item) }
            Button(L10n.tr("Reveal in Finder")) { revealInFinder(item) }
            Button(L10n.tr("Open in Finder")) { openInFinder(item) }
            Button(L10n.tr("Quick Look")) { quickLook(actionItems) }
            Button(L10n.tr("Rename")) { startRename() }
                .disabled(actionItems.count != 1 || !item.online)
            Divider()
            Button(L10n.tr("Copy File")) { copyFiles(actionItems) }
            Button(L10n.tr("Copy Filename")) { copyFilenames(actionItems) }
            Button(L10n.tr("Copy Path")) { copyPaths(actionItems) }
            Divider()
            Button(L10n.tr("Move to Trash")) { trashFiles(actionItems) }
                .disabled(actionItems.contains(where: { !$0.online }))
            Button(L10n.tr("Open in Terminal")) { openInTerminal(item) }
        }
        .onDrag {
            guard IndexedFileAccess.validate([item], showAlert: false) else { return NSItemProvider() }
            let fullPath = item.path + "/" + item.name
            return NSItemProvider(object: NSURL(fileURLWithPath: fullPath))
        }
        .onTapGesture(count: 1) {
            let now = Date()
            let isDoubleClick = lastClickTime.map {
                now.timeIntervalSince($0) < NSEvent.doubleClickInterval
            } ?? false

            if isDoubleClick {
                lastClickTime = nil
                cancelRename()
                if NSEvent.modifierFlags.contains(.command) {
                    revealInFinder(item)
                } else {
                    openFile(item)
                }
                return
            }

            lastClickTime = now

            if NSEvent.modifierFlags.contains(.command) {
                onSelect(false, true)
            } else if NSEvent.modifierFlags.contains(.shift) {
                onSelect(true, false)
            } else {
                if item.online, isSelected, let last = lastSelectTime, now.timeIntervalSince(last) > 0.5 {
                    startRename()
                } else {
                    cancelRename()
                    onSelect(false, false)
                }
                lastSelectTime = now
            }
        }
        .onChange(of: requestedRename) {
            if requestedRename {
                startRename()
            }
        }
        .alert(L10n.tr("Rename Failed"), isPresented: $showRenameError) {
            Button("OK") {}
        } message: {
            Text(renameError ?? "")
        }
    }

    private func fileIcon(for item: FileItem) -> Image {
        Image(nsImage: FileIconCache.shared.icon(for: item))
    }

    /// Renders a single column's content for this row.
    @ViewBuilder
    private func cell(for column: ResultColumn,
                      highlighted: (nameText: Text, pathText: Text),
                      iconSize: CGFloat) -> some View {
        switch column {
        case .name:
            HStack(spacing: 8) {
                fileIcon(for: item)
                    .resizable()
                    .aspectRatio(contentMode: .fit)
                    .frame(width: iconSize, height: iconSize)
                if isActivelyRenaming {
                    RenameTextField(text: $editingName,
                                    onCommit: { commitRename() },
                                    onCancel: { cancelRename() })
                } else {
                    highlighted.nameText.lineLimit(1)
                        .help(item.name)
                    if !item.online {
                        Label(L10n.tr("Offline"), systemImage: "externaldrive.badge.xmark")
                            .font(.system(size: 10 * zoom))
                            .foregroundStyle(.secondary)
                            .labelStyle(.titleAndIcon)
                            .fixedSize()
                            .help(L10n.tr("%@ · Offline", item.databaseName))
                    }
                }
            }
        case .path:
            highlighted.pathText
                .lineLimit(1)
                .help(item.databaseName + "\n" + item.path)
        case .ext:
            Text(item.fileExtension)
                .font(secondaryFont)
                .foregroundColor(.secondary)
                .lineLimit(1)
                .help(item.fileExtension)
        case .size:
            Text(item.type == 1 ? formatSize(item.size) : "")
                .font(secondaryFont)
                .foregroundColor(.secondary)
                .lineLimit(1)
        case .modified:
            Text(formatDate(item.modTime))
                .font(secondaryFont)
                .foregroundColor(.secondary)
                .lineLimit(1)
        case .accessed:
            Text(accessDateText ?? "—")
                .font(secondaryFont)
                .foregroundColor(.secondary)
                .lineLimit(1)
        case .created:
            Text(creationDateText ?? "—")
                .font(secondaryFont)
                .foregroundColor(.secondary)
                .lineLimit(1)
        case .fileType:
            Text(fileTypeDescription)
                .font(secondaryFont)
                .foregroundColor(.secondary)
                .lineLimit(1)
                .help(fileTypeDescription)
        }
    }

    private var rowBackground: Color {
        if isSelected {
            return Color.accentColor.opacity(0.24)
        }
        return isHovered ? Color.accentColor.opacity(0.12) : Color.clear
    }

    private var contextActionItems: [FileItem] {
        selectedItems.isEmpty || !selectedItems.contains(where: { $0.id == item.id })
            ? [item]
            : selectedItems
    }

    private func formatSize(_ bytes: UInt64) -> String {
        ByteCountFormatter.string(fromByteCount: Int64(clamping: bytes), countStyle: .file)
    }

    private func formatDate(_ modTime: time_t) -> String {
        let date = Date(timeIntervalSince1970: TimeInterval(modTime))
        return date.formatted(date: .abbreviated, time: .shortened)
    }

    private func formatDate(_ date: Date) -> String {
        date.formatted(date: .abbreviated, time: .shortened)
    }

    // Re-run the lazy load when the item changes or when a date column is toggled on.
    private var lazyDateTaskID: String {
        "\(item.id)|\(item.online)|\(settings.showAccessDate ? 1 : 0)\(settings.showCreationDate ? 1 : 0)"
    }

    /// Lazily read access/creation times for the current (visible) row only.
    /// Falls back to "—" on failure; cached in @State so scrolling does not re-do IO.
    private func loadLazyDatesIfNeeded() {
        let needAccess = settings.showAccessDate && accessDateText == nil
        let needCreation = settings.showCreationDate && creationDateText == nil
        guard needAccess || needCreation else { return }
        guard IndexedFileAccess.validate([item], showAlert: false) else {
            accessDateText = nil
            creationDateText = nil
            return
        }

        let url = URL(fileURLWithPath: item.fullPath)
        let values = try? url.resourceValues(forKeys: [.contentAccessDateKey, .creationDateKey])
        if needAccess {
            accessDateText = values?.contentAccessDate.map(formatDate) ?? "—"
        }
        if needCreation {
            creationDateText = values?.creationDate.map(formatDate) ?? "—"
        }
    }

    /// Friendly file-type description. Containers/symlinks/apps use item.type;
    /// regular files use UTType from the extension, falling back to the uppercased extension.
    private var fileTypeDescription: String {
        switch item.type {
        case 2: return L10n.tr("Folder")
        case 3: return L10n.tr("Alias")
        case 5: return L10n.tr("Application")
        default: break
        }
        if item.name.hasSuffix(".app") { return L10n.tr("Application") }
        let ext = (item.name as NSString).pathExtension
        if !ext.isEmpty,
           let utType = UTType(filenameExtension: ext),
           let description = utType.localizedDescription {
            return description
        }
        return ext.isEmpty ? "—" : ext.uppercased()
    }

    private func openFile(_ item: FileItem) {
        guard IndexedFileAccess.validate([item]) else { return }
        FileActions.open(URL(fileURLWithPath: item.fullPath), application: item.type == 5)
    }

    private func revealInFinder(_ item: FileItem) {
        guard IndexedFileAccess.validate([item]) else { return }
        NSWorkspace.shared.selectFile(item.fullPath, inFileViewerRootedAtPath: "")
    }

    private func openInFinder(_ item: FileItem) {
        guard IndexedFileAccess.validate([item]) else { return }
        FileActions.open(URL(fileURLWithPath: item.path))
    }

    private var isActivelyRenaming: Bool {
        localRenaming || requestedRename
    }

    private func startRename() {
        guard IndexedFileAccess.validate([item]) else {
            cancelRename()
            return
        }
        editingName = item.name
        localRenaming = true
    }

    private func cancelRename() {
        localRenaming = false
        onRenameComplete?()
    }

    private func commitRename() {
        localRenaming = false
        onRenameComplete?()
        guard IndexedFileAccess.validate([item]) else { return }
        let newName = editingName.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !newName.isEmpty, newName != item.name else { return }
        if newName.contains("/") || newName.contains("\0") {
            NSSound.beep()
            renameError = L10n.tr("Filename cannot contain / or null characters")
            showRenameError = true
            return
        }
        if newName.hasPrefix(".") {
            let oldHasPrefix = item.name.hasPrefix(".")
            if !oldHasPrefix {
                // Allow but don't block — user may intentionally hide a file
            }
        }
        let oldPath = item.path + "/" + item.name
        let newPath = item.path + "/" + newName
        do {
            try FileManager.default.moveItem(atPath: oldPath, toPath: newPath)
            onRenameSuccess?(item.id, newName)
        } catch {
            NSSound.beep()
            renameError = error.localizedDescription
            showRenameError = true
        }
    }

    private func copyFiles(_ items: [FileItem]) {
        guard !items.isEmpty, IndexedFileAccess.validate(items) else { return }
        NSPasteboard.general.clearContents()
        NSPasteboard.general.writeObjects(items.map { NSURL(fileURLWithPath: $0.fullPath) })
    }

    private func copyFilename(_ item: FileItem) {
        NSPasteboard.general.clearContents()
        NSPasteboard.general.setString(item.name, forType: .string)
    }

    private func copyFilenames(_ items: [FileItem]) {
        guard !items.isEmpty else { return }
        NSPasteboard.general.clearContents()
        NSPasteboard.general.setString(items.map(\.name).joined(separator: "\n"), forType: .string)
    }

    private func copyPaths(_ items: [FileItem]) {
        guard !items.isEmpty else { return }
        NSPasteboard.general.clearContents()
        NSPasteboard.general.setString(items.map(\.fullPath).joined(separator: "\n"), forType: .string)
    }

    private func trashFiles(_ items: [FileItem]) {
        guard !items.isEmpty, IndexedFileAccess.validate(items) else { return }
        let removed = FileActions.trash(items.map { URL(fileURLWithPath: $0.fullPath) })
        onDeleteItems?(items.filter { removed.contains($0.fullPath) }.map(\.id))
    }

    private func openInTerminal(_ item: FileItem) {
        guard IndexedFileAccess.validate([item]) else { return }
        FileActions.openTerminal(at: item.path)
    }

    private func quickLook(_ items: [FileItem]) {
        guard IndexedFileAccess.validate(items) else { return }
        QuickLookPreviewController.shared.open(urls: items.map { URL(fileURLWithPath: $0.fullPath) })
    }
}

/// Identifies a result column. Centralizes the column's title, width range,
/// stored-width key, sortability, alignment and visibility toggle so that both
/// the header and the rows render from a single ordered source of truth.
enum ResultColumn: String, CaseIterable, Identifiable, Codable {
    case name
    case path
    case ext
    case size
    case modified
    case accessed
    case created
    case fileType

    var id: String { rawValue }

    /// `name` is always the first column and cannot be reordered or hidden.
    static let fixedLeading: ResultColumn = .name

    var title: String {
        switch self {
        case .name: return L10n.tr("Name")
        case .path: return L10n.tr("Path")
        case .ext: return L10n.tr("Ext")
        case .size: return L10n.tr("Size")
        case .modified: return L10n.tr("Modified Date")
        case .accessed: return L10n.tr("Accessed Date")
        case .created: return L10n.tr("Created Date")
        case .fileType: return L10n.tr("Kind")
        }
    }

    var widthRange: ClosedRange<CGFloat> {
        switch self {
        case .name: return 160...520
        case .path: return 180...800
        case .ext: return 52...120
        case .size: return 72...150
        case .modified: return 120...240
        case .accessed: return 120...240
        case .created: return 120...240
        case .fileType: return 100...240
        }
    }

    var defaultWidth: CGFloat {
        switch self {
        case .name: return 260
        case .path: return 260
        case .ext: return 68
        case .size: return 92
        case .modified: return 150
        case .accessed: return 150
        case .created: return 150
        case .fileType: return 130
        }
    }

    /// Sortable columns map to a `SortField`; the rest return nil.
    var sortField: SortField? {
        switch self {
        case .name: return .name
        case .path: return .path
        case .ext: return .ext
        case .size: return .size
        case .modified: return .modified
        case .accessed, .created, .fileType: return nil
        }
    }

    var alignment: Alignment {
        self == .size ? .trailing : .leading
    }

    /// Whether the column is currently shown, given the display toggles.
    /// `name` is always visible.
    @MainActor
    func isVisible(_ settings: AppSettings) -> Bool {
        switch self {
        case .name: return true
        case .path: return settings.showPath
        case .ext: return settings.showExtension
        case .size: return settings.showSize
        case .modified: return settings.showModifiedDate
        case .accessed: return settings.showAccessDate
        case .created: return settings.showCreationDate
        case .fileType: return settings.showFileType
        }
    }

    /// Plain text used to measure auto-fit column width. Access/creation dates
    /// are lazy-loaded per row, so they reuse the modified timestamp as a width
    /// proxy (all dates render at a similar width) to avoid stat()ing files.
    func autoFitText(for item: FileItem) -> String {
        switch self {
        case .name: return item.name
        case .path: return item.path
        case .ext: return item.fileExtension
        case .size:
            return (item.type == 1 && item.size > 0)
                ? ByteCountFormatter.string(fromByteCount: Int64(clamping: item.size), countStyle: .file)
                : ""
        case .modified, .accessed, .created:
            return Date(timeIntervalSince1970: TimeInterval(item.modTime))
                .formatted(date: .abbreviated, time: .shortened)
        case .fileType:
            if let type = UTType(filenameExtension: item.fileExtension),
               let desc = type.localizedDescription {
                return desc
            }
            return item.fileExtension.uppercased()
        }
    }
}

final class ResultColumnLayout: ObservableObject {
    /// Spacing between adjacent columns, matching the row HStack spacing.
    static let columnSpacing: CGFloat = 10
    /// Horizontal padding applied to each row's content HStack.
    static let rowHorizontalPadding: CGFloat = 6

    private enum Key {
        static let columnOrder = "settings.resultColumnOrder"
        static func width(_ column: ResultColumn) -> String {
            "settings.resultColumnWidth.\(column.rawValue)"
        }
    }

    /// Persisted display order. `name` is forced to the front; the remaining
    /// columns follow in the user's chosen order.
    @Published var columnOrder: [ResultColumn] { didSet { saveColumnOrder() } }
    /// Per-column stored width (unscaled).
    @Published var widths: [ResultColumn: CGFloat] { didSet { saveWidths(oldValue) } }

    private let defaults = UserDefaults.standard
    private var isLoading = false

    init() {
        isLoading = true
        // Load persisted widths, falling back to per-column defaults.
        var loadedWidths: [ResultColumn: CGFloat] = [:]
        for column in ResultColumn.allCases {
            let stored = defaults.object(forKey: Key.width(column)) as? Double
            let value = stored.map { CGFloat($0) } ?? column.defaultWidth
            loadedWidths[column] = clamped(value, column.widthRange.lowerBound, column.widthRange.upperBound)
        }
        widths = loadedWidths

        // Load persisted order, then normalize (name first, dedupe, append any new columns).
        let storedOrder = (defaults.stringArray(forKey: Key.columnOrder) ?? [])
            .compactMap { ResultColumn(rawValue: $0) }
        columnOrder = Self.normalizedOrder(storedOrder)
        isLoading = false
    }

    /// Ensures `name` is first, removes duplicates, and appends any columns
    /// missing from the stored order (e.g. after an app update adds a column).
    private static func normalizedOrder(_ order: [ResultColumn]) -> [ResultColumn] {
        var result: [ResultColumn] = [.fixedLeading]
        var seen: Set<ResultColumn> = [.fixedLeading]
        for column in order where column != .fixedLeading && !seen.contains(column) {
            result.append(column)
            seen.insert(column)
        }
        for column in ResultColumn.allCases where !seen.contains(column) {
            result.append(column)
            seen.insert(column)
        }
        return result
    }

    /// Columns in display order that are currently visible.
    @MainActor
    func visibleColumns(_ settings: AppSettings) -> [ResultColumn] {
        columnOrder.filter { $0.isVisible(settings) }
    }

    /// Width of a single column, scaled by zoom.
    func width(_ column: ResultColumn, zoom: CGFloat) -> CGFloat {
        (widths[column] ?? column.defaultWidth) * zoom
    }

    /// Total content width = sum of visible column widths + inter-column spacing
    /// + the row's horizontal padding on both sides. Used to size both the
    /// header and the rows so they scroll horizontally in sync.
    @MainActor
    func totalWidth(_ settings: AppSettings, zoom: CGFloat) -> CGFloat {
        let visible = visibleColumns(settings)
        let columnsWidth = visible.reduce(CGFloat(0)) { $0 + width($1, zoom: zoom) }
        let spacing = CGFloat(max(0, visible.count - 1)) * Self.columnSpacing
        return columnsWidth + spacing + Self.rowHorizontalPadding * 2
    }

    /// A binding to a column's stored (unscaled) width, clamped to its range.
    func widthBinding(_ column: ResultColumn) -> Binding<CGFloat> {
        Binding(
            get: { self.widths[column] ?? column.defaultWidth },
            set: { self.widths[column] = clamped($0, column.widthRange.lowerBound, column.widthRange.upperBound) }
        )
    }

    /// Move a non-fixed column to land before `target` (or to the end when nil).
    func move(_ column: ResultColumn, before target: ResultColumn?) {
        guard column != .fixedLeading, column != target else { return }
        var order = columnOrder
        order.removeAll { $0 == column }
        if let target, let index = order.firstIndex(of: target) {
            order.insert(column, at: index)
        } else {
            order.append(column)
        }
        columnOrder = Self.normalizedOrder(order)
    }

    private func saveColumnOrder() {
        guard !isLoading else { return }
        defaults.set(columnOrder.map(\.rawValue), forKey: Key.columnOrder)
    }

    private func saveWidths(_ oldValue: [ResultColumn: CGFloat]) {
        guard !isLoading else { return }
        for (column, value) in widths where oldValue[column] != value {
            defaults.set(Double(value), forKey: Key.width(column))
        }
    }
}

@MainActor
final class QuickLookPreviewController: NSObject, QLPreviewPanelDataSource, QLPreviewPanelDelegate {
    static let shared = QuickLookPreviewController()
    private var urls: [URL] = []

    func open(urls: [URL]) {
        guard !urls.isEmpty else { return }
        self.urls = urls
        let panel = QLPreviewPanel.shared()!
        panel.dataSource = self
        panel.delegate = self
        panel.currentPreviewItemIndex = 0
        panel.reloadData()
        panel.makeKeyAndOrderFront(nil)
    }

    func numberOfPreviewItems(in panel: QLPreviewPanel!) -> Int {
        urls.count
    }

    func previewPanel(_ panel: QLPreviewPanel!, previewItemAt index: Int) -> (any QLPreviewItem)! {
        guard urls.indices.contains(index) else { return nil }
        return urls[index] as NSURL
    }
}

/// NSTextField wrapper that commits on focus loss and cancels on Escape.
/// Uses a local mouse-down event monitor to detect clicks outside the field.
private struct RenameTextField: NSViewRepresentable {
    @Binding var text: String
    var onCommit: () -> Void
    var onCancel: () -> Void

    func makeCoordinator() -> Coordinator { Coordinator(self) }

    func makeNSView(context: Context) -> NSTextField {
        let field = NSTextField()
        field.isBordered = true
        field.bezelStyle = .roundedBezel
        field.font = .systemFont(ofSize: NSFont.systemFontSize(for: .small))
        field.focusRingType = .exterior
        field.delegate = context.coordinator
        field.stringValue = text
        context.coordinator.field = field
        DispatchQueue.main.async {
            field.window?.makeFirstResponder(field)
            field.currentEditor()?.selectAll(nil)
            context.coordinator.installClickMonitor()
        }
        return field
    }

    func updateNSView(_ field: NSTextField, context: Context) {
        context.coordinator.parent = self
    }

    static func dismantleNSView(_ field: NSTextField, coordinator: Coordinator) {
        coordinator.removeClickMonitor()
    }

    class Coordinator: NSObject, NSTextFieldDelegate {
        var parent: RenameTextField
        weak var field: NSTextField?
        private var didEnd = false
        private var clickMonitor: Any?

        init(_ parent: RenameTextField) { self.parent = parent }

        func installClickMonitor() {
            guard clickMonitor == nil else { return }
            clickMonitor = NSEvent.addLocalMonitorForEvents(matching: [.leftMouseDown, .rightMouseDown]) { [weak self] event in
                guard let self, let field = self.field, !self.didEnd else { return event }
                let locationInField = field.convert(event.locationInWindow, from: nil)
                if !field.bounds.contains(locationInField) {
                    self.parent.text = field.stringValue
                    self.finish(commit: true)
                }
                return event
            }
        }

        func removeClickMonitor() {
            if let monitor = clickMonitor {
                NSEvent.removeMonitor(monitor)
                clickMonitor = nil
            }
        }

        func controlTextDidChange(_ obj: Notification) {
            guard let field = obj.object as? NSTextField else { return }
            parent.text = field.stringValue
        }

        func controlTextDidEndEditing(_ obj: Notification) {
            guard let field = obj.object as? NSTextField else { return }
            parent.text = field.stringValue
            let isCancel = (obj.userInfo?["NSTextMovement"] as? Int) == NSTextMovement.cancel.rawValue
            finish(commit: !isCancel)
        }

        private func finish(commit: Bool) {
            guard !didEnd else { return }
            didEnd = true
            removeClickMonitor()
            if commit {
                parent.onCommit()
            } else {
                parent.onCancel()
            }
        }

        deinit {
            removeClickMonitor()
        }
    }
}
