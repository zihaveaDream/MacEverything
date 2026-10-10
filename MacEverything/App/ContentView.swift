import SwiftUI
import Quartz
import UniformTypeIdentifiers

// MARK: - Embedded Preview Panel

private struct EmbeddedPreviewPanel: NSViewRepresentable {
    let url: URL?

    func makeNSView(context: Context) -> QLPreviewView {
        let view = QLPreviewView(frame: .zero, style: .normal)!
        view.autostarts = true
        return view
    }

    func updateNSView(_ nsView: QLPreviewView, context: Context) {
        nsView.previewItem = url.map { $0 as NSURL }
    }
}

struct ContentView: View {
    @StateObject private var viewModel = SearchViewModel()
    @StateObject private var columnLayout = ResultColumnLayout()
    @ObservedObject private var service = SearchServiceModel.shared
    @ObservedObject private var searchOptions = SearchOptions.shared
    @ObservedObject private var settings = AppSettings.shared
    @State private var scrollViewID = 0
    @State private var hostWindow: NSWindow?
    @FocusState private var isSearchFieldFocused: Bool
    @Environment(\.tabID) private var tabID
    @State private var resultListFocused = false
    @State private var showPathFilter = false
    @State private var showHistoryPopover = false

    var body: some View {
        HStack(spacing: 0) {
        VStack(spacing: 0) {
            WindowReader { window in
                hostWindow = window
                updateSearchWindowTitle()
            }
            .frame(width: 0, height: 0)

            // Permission banner
            PermissionView()

            // Search bar (Alfred-style)
            HStack(spacing: 12) {
                Image(systemName: "magnifyingglass")
                    .font(.system(size: 26, weight: .medium))
                    .foregroundColor(Color(hex: settings.accentColorHex))
                HighlightedSearchField(
                    text: $viewModel.searchText,
                    placeholder: settings.contentIndexingEnabled
                        ? L10n.tr("Search filenames (Chinese initials supported; Cmd+N for new search; infile: for content)")
                        : L10n.tr("Search filenames (Chinese initials supported; Cmd+N for new search)"),
                    ghostSuggestion: viewModel.ghostSuggestion,
                    isFocused: $isSearchFieldFocused,
                    onTab: {
                        if viewModel.ghostSuggestion != nil {
                            viewModel.acceptGhostSuggestion()
                            return true
                        }
                        return false
                    },
                    onSubmit: {
                        viewModel.submitSearch()
                    },
                    onF2: {
                        viewModel.requestRenameForSelected()
                    },
                    onCmdDelete: {
                        viewModel.deleteSelectedFile()
                    },
                    onArrowDown: {
                        if viewModel.searchText.isEmpty {
                            showHistoryPopover = true
                            return true
                        }
                        guard !viewModel.isContentSearch, !viewModel.displayItems.isEmpty else { return false }
                        resultListFocused = true
                        return true
                    },
                    onEscape: {
                        handleEscape()
                    }
                )
                .frame(height: 36)
                .onChange(of: viewModel.searchText) {
                    viewModel.onSearchTextChanged()
                    updateSearchWindowTitle()
                    updateTabTitle()
                }
                SearchOptionBadges(options: searchOptions)
                Button {
                    showHistoryPopover.toggle()
                } label: {
                    Image(systemName: "clock.arrow.circlepath")
                        .font(.system(size: 17))
                        .foregroundColor(.secondary)
                }
                .buttonStyle(.plain)
                .help(L10n.tr("Search History"))
                .popover(isPresented: $showHistoryPopover, arrowEdge: .bottom) {
                    SearchHistoryPopoverContent(
                        entries: viewModel.historyStore.recentEntries(),
                        onSelect: { query in
                            showHistoryPopover = false
                            viewModel.searchText = query
                        }
                    )
                }
                Button {
                    NSApp.activate(ignoringOtherApps: true)
                    GeneralSettingsWindowController.shared.showWindow()
                } label: {
                    Image(systemName: "gearshape")
                        .font(.system(size: 17))
                        .foregroundColor(.secondary)
                }
                .buttonStyle(.plain)
                .help(L10n.tr("Settings..."))
                .accessibilityLabel(L10n.tr("Settings..."))
                if !viewModel.searchText.isEmpty {
                    Button {
                        viewModel.searchText = ""
                        // H-8: .onChange(of: searchText) will trigger onSearchTextChanged() automatically
                    } label: {
                        Image(systemName: "xmark.circle.fill")
                            .font(.system(size: 18))
                            .foregroundColor(.secondary)
                    }
                    .buttonStyle(.plain)
                    .accessibilityIdentifier("clearButton")
                }
            }
            .padding(.horizontal, 16)
            .padding(.vertical, 16)
            .background(.ultraThinMaterial)
            .cornerRadius(10)
            .overlay(
                RoundedRectangle(cornerRadius: 10)
                    .stroke(Color(hex: settings.accentColorHex), lineWidth: 2)
            )
            .padding(.horizontal, 8)
            .padding(.top, 8)

            if !viewModel.isContentSearch {
                QuickFilterBar(
                    quickFilter: $viewModel.quickFilter,
                    pathFilter: $viewModel.pathFilter,
                    showPathFilter: $showPathFilter
                )
                .padding(.horizontal, 8)
                .padding(.vertical, 6)
            }

            Divider()

            // Status bar
            HStack {
                if service.isScanning {
                    ProgressView()
                        .controlSize(.small)
                    Text(service.isLoadingIndex ? L10n.tr("Loading saved index...") : L10n.tr("Scanning... %d items scanned", Int(service.scannedCount)))
                        .foregroundColor(.secondary)
                } else if service.scanComplete {
                    if service.isSyncing {
                        ProgressView()
                            .controlSize(.small)
                        Text(L10n.tr("Syncing..."))
                            .foregroundColor(.orange)
                    } else if service.isMonitoring {
                        Circle()
                            .fill(.green)
                            .frame(width: 6, height: 6)
                        Text(L10n.tr("Live"))
                            .foregroundColor(.green)
                            .fontWeight(.medium)
                    }
                    Text(L10n.tr("%d files indexed (memory %@)",
                                 Int(service.totalRecords),
                                 formattedIndexMemory(service.indexMemoryBytes)))
                        .foregroundColor(.secondary)
                        .accessibilityIdentifier("indexedCount")
                    if service.isContentIndexing, let progress = service.contentIndexProgress {
                        Text("·")
                            .foregroundColor(.secondary)
                        ProgressView()
                            .controlSize(.small)
                        Text(L10n.tr("Content indexing %d/%d", Int(progress.indexed), Int(progress.total)))
                            .foregroundColor(.orange)
                    }
                    if viewModel.totalMatches > 0 {
                        Text("·")
                            .foregroundColor(.secondary)
                        if viewModel.resultLimitReached {
                            Text(L10n.tr("More than %d results", Int(settings.snapshot.maxResults)))
                                .foregroundColor(.secondary)
                                .accessibilityIdentifier("matchCount")
                        } else {
                            Text(L10n.tr("%d matches", viewModel.totalMatches))
                                .foregroundColor(.secondary)
                                .accessibilityIdentifier("matchCount")
                        }
                        Text("·")
                            .foregroundColor(.secondary)
                        Text(String(format: "%.1fms", viewModel.queryTimeMs))
                            .foregroundColor(.secondary)
                    }
                }
                Spacer()
            }
            .font(.callout)
            .padding(.horizontal, 12)
            .padding(.vertical, 6)
            .background(Color(nsColor: .controlBackgroundColor))
            .accessibilityIdentifier("statusBar")

            Divider()

            // Findbar (⌘F)
            if viewModel.showFindbar {
                HStack(spacing: 8) {
                    Image(systemName: "line.3.horizontal.decrease.circle")
                        .foregroundColor(.orange)
                    TextField(L10n.tr("Find in results..."), text: $viewModel.findbarFilter)
                        .textFieldStyle(.plain)
                        .font(.callout)
                        .onChange(of: viewModel.findbarFilter) {
                            viewModel.onFindbarFilterChanged()
                        }
                    if !viewModel.findbarFilter.isEmpty {
                        Button {
                            viewModel.findbarFilter = ""
                            viewModel.onFindbarFilterChanged()
                        } label: {
                            Image(systemName: "xmark.circle.fill")
                                .foregroundColor(.secondary)
                        }
                        .buttonStyle(.plain)
                    }
                    Button {
                        viewModel.toggleFindbar()
                    } label: {
                        Image(systemName: "xmark")
                            .font(.system(size: 10, weight: .bold))
                            .foregroundColor(.secondary)
                    }
                    .buttonStyle(.plain)
                }
                .padding(.horizontal, 12)
                .padding(.vertical, 5)
                .background(Color(nsColor: .controlBackgroundColor))

                Divider()
            }

            // Results list
            if service.isScanning {
                VStack(spacing: 12) {
                    Spacer()
                    ProgressView()
                        .controlSize(.large)
                    Text(service.isLoadingIndex ? L10n.tr("Loading saved index...") : L10n.tr("Indexing files... %d items scanned", Int(service.scannedCount)))
                        .font(.callout)
                        .foregroundColor(.secondary)
                    Spacer()
                }
            } else if viewModel.isContentSearch {
                // Content search results
                if viewModel.contentResults.isEmpty && !viewModel.contentKeyword.isEmpty && service.scanComplete {
                    VStack(spacing: 8) {
                        Spacer()
                        if service.isContentIndexing {
                            ProgressView()
                                .controlSize(.large)
                                .padding(.bottom, 4)
                            Text(L10n.tr("Content index is building..."))
                                .font(.headline)
                                .foregroundColor(.orange)
                            if let progress = service.contentIndexProgress {
                                Text(L10n.tr("Indexed %d / %d files", Int(progress.indexed), Int(progress.total)))
                                    .font(.subheadline)
                                    .foregroundColor(.secondary)
                            }
                            Text(L10n.tr("Search results will appear after indexing completes"))
                                .font(.caption)
                                .foregroundColor(.secondary)
                        } else {
                            Image(systemName: "doc.text.magnifyingglass")
                                .font(.system(size: 36))
                                .foregroundColor(.secondary.opacity(0.5))
                                .padding(.bottom, 4)
                            Text(L10n.tr("No content matches found"))
                                .foregroundColor(.secondary)
                            if service.contentIndexedCount == 0 {
                                Text(L10n.tr("No files indexed. Configure extensions in Content Settings."))
                                    .font(.caption)
                                    .foregroundColor(.secondary)
                            }
                        }
                        Spacer()
                    }
                } else if viewModel.contentKeyword.isEmpty {
                    VStack {
                        Spacer()
                        Text(L10n.tr("Type a keyword after infile: to search file contents"))
                            .foregroundColor(.secondary)
                        Spacer()
                    }
                } else {
                    ScrollView {
                        LazyVStack(spacing: 0) {
                            ForEach(viewModel.contentResults) { item in
                                ContentResultRow(item: item, hints: viewModel.highlightHints,
                                    onDelete: {
                                        viewModel.removeContentItem(id: item.id)
                                    })
                                    .padding(.horizontal, 8)
                                    .padding(.vertical, 2)
                            }
                        }
                    }
                    .id(scrollViewID)
                    .accessibilityIdentifier("contentResultsList")

                    if viewModel.totalMatches > 0 {
                        HStack {
                            Spacer()
                            Text(L10n.tr("%d content matches", viewModel.contentResults.count))
                                .font(.callout)
                                .foregroundColor(.secondary)
                                .padding(8)
                            Spacer()
                        }
                        .background(Color(nsColor: .controlBackgroundColor))
                    }
                }
            } else if viewModel.displayItems.isEmpty && !viewModel.searchText.isEmpty && service.scanComplete {
                VStack {
                    Spacer()
                    Text(L10n.tr("No results found"))
                        .foregroundColor(.secondary)
                        .accessibilityIdentifier("noResultsLabel")
                    Spacer()
                }
            } else {
                if viewModel.showingRecent && !viewModel.displayItems.isEmpty {
                    HStack {
                        HStack(spacing: 4) {
                            Image(systemName: "clock")
                            Text(L10n.tr("Recent Files"))
                                .font(.callout)
                                .fontWeight(.medium)
                        }
                        .foregroundColor(.white)
                        .padding(.horizontal, 8)
                        .padding(.vertical, 3)
                        .background(
                            RoundedRectangle(cornerRadius: 5)
                                .fill(Color.orange)
                        )
                        Spacer()
                    }
                    .padding(.horizontal, 12)
                    .padding(.vertical, 4)
                }

                // Header + rows share a horizontal ScrollView so columns can exceed
                // the window width; the header stays pinned above the vertically
                // scrolling rows and both use contentWidth to scroll in sync.
                GeometryReader { geo in
                    let totalWidth = columnLayout.totalWidth(settings, zoom: CGFloat(settings.viewZoomLevel))
                    // Compute the multi-selection once per render and pass it to
                    // every row, instead of each row recomputing this O(n) filter.
                    let rowSelectedItems = viewModel.selectedItemsInDisplayOrder()
                    // Fill the viewport when columns are narrower than the window so
                    // rows, header, and the vertical scrollbar reach the right edge;
                    // scroll horizontally only when the columns exceed the width.
                    let contentWidth = max(totalWidth, geo.size.width)
                    ScrollView(.horizontal, showsIndicators: true) {
                    VStack(spacing: 0) {
                        if !viewModel.displayItems.isEmpty {
                            ResultHeaderView(viewModel: viewModel, totalWidth: contentWidth)
                                .environmentObject(columnLayout)
                        }

                        ScrollViewReader { scrollProxy in
                            ScrollView(.vertical) {
                                LazyVStack(spacing: 0) {
                                    ForEach(viewModel.displayItems) { item in
                                        ResultRow(
                                            item: item,
                                            hints: viewModel.highlightHints,
                                            isSelected: viewModel.selectedItemIDs.contains(item.id),
                                            requestedRename: viewModel.renameRequestedItemID == item.id,
                                            selectedItems: rowSelectedItems,
                                            onSelect: { extending, toggling in
                                                viewModel.select(item, extending: extending, toggling: toggling)
                                                resultListFocused = true
                                                isSearchFieldFocused = false
                                            },
                                            onRenameComplete: {
                                                viewModel.renameRequestedItemID = nil
                                            },
                                            onRenameSuccess: { oldID, newName in
                                                viewModel.updateItemName(oldID: oldID, newName: newName)
                                            },
                                            onDeleteItems: { ids in
                                                for id in ids {
                                                    viewModel.removeItemFromResults(id: id)
                                                }
                                            }
                                        )
                                            .environmentObject(columnLayout)
                                            .frame(width: contentWidth, alignment: .leading)
                                            .padding(.vertical, 2)
                                            .id(item.id)
                                    }
                                    if viewModel.hasMoreResults {
                                        HStack {
                                            Spacer()
                                            ProgressView()
                                                .controlSize(.small)
                                            Text(L10n.tr("Loading more results..."))
                                                .font(.callout)
                                                .foregroundColor(.secondary)
                                            Spacer()
                                        }
                                        .padding(.vertical, 8)
                                        .onAppear {
                                            viewModel.loadMore()
                                        }
                                    }
                                }
                            }
                            .id(scrollViewID)
                            .accessibilityIdentifier("fileResultsList")
                            .animation(.easeInOut(duration: 0.25), value: viewModel.showingRecent)
                            .background(
                                ResultListKeyHandler(
                                    viewModel: viewModel,
                                    wantsFocus: $resultListFocused,
                                    onReturnFocusToSearch: {
                                        resultListFocused = false
                                        isSearchFieldFocused = true
                                    },
                                    onEscape: {
                                        handleEscape()
                                    },
                                    onForwardCharacter: { chars in
                                        resultListFocused = false
                                        viewModel.searchText += chars
                                        isSearchFieldFocused = true
                                    }
                                )
                                .frame(width: 0, height: 0)
                            )
                            .onChange(of: viewModel.selectedItemID) {
                                if let id = viewModel.selectedItemID {
                                    // Scroll only enough to reveal the selection. Using
                                    // anchor:.center would yank every click to the middle
                                    // even when the row is already fully visible.
                                    scrollProxy.scrollTo(id)
                                }
                            }
                        }
                    }
                    .frame(width: contentWidth, alignment: .leading)
                }
                }
                .padding(.horizontal, 8)

                SelectionInfoBar(viewModel: viewModel)

                if viewModel.totalMatches > 0 {
                    HStack {
                        Spacer()
                        Text(viewModel.resultLimitReached
                             ? L10n.tr("Result %d, total results limited to %d; add search terms.", viewModel.displayItems.count, Int(settings.snapshot.maxResults))
                             : L10n.tr("Showing %d of %d results", viewModel.displayItems.count, viewModel.totalMatches))
                            .font(.callout)
                            .foregroundColor(.secondary)
                            .padding(8)
                        Spacer()
                    }
                    .background(Color(nsColor: .controlBackgroundColor))
                }
            }
        }

        if settings.showPreviewPanel {
            Divider()
            EmbeddedPreviewPanel(url: previewURL)
                .frame(minWidth: 200, idealWidth: 300, maxWidth: 500)
        }
        }
        .frame(minWidth: 600, minHeight: 400)
        .onAppear {
            updateSearchWindowTitle()
        }
        .onReceive(NotificationCenter.default.publisher(for: .clearContentIndex)) { _ in
            viewModel.clearContentResults()
        }
        .onReceive(NotificationCenter.default.publisher(for: .searchServiceDidRefresh)) { _ in
            viewModel.refreshForServiceUpdate()
        }
        .onChange(of: viewModel.quickFilter) {
            viewModel.onQuickFilterChanged()
        }
        .onChange(of: viewModel.pathFilter) {
            viewModel.onPathFilterChanged()
        }
        .onReceive(NotificationCenter.default.publisher(for: NSApplication.didBecomeActiveNotification)) { _ in
            viewModel.onWindowFocusChanged(true)
            resultListFocused = false
            isSearchFieldFocused = true
        }
        .onReceive(NotificationCenter.default.publisher(for: NSApplication.didResignActiveNotification)) { _ in
            viewModel.onWindowFocusChanged(false)
        }
        .onReceive(NotificationCenter.default.publisher(for: NSWindow.didDeminiaturizeNotification)) { _ in
            scrollViewID += 1
        }
        .onReceive(NotificationCenter.default.publisher(for: .toggleFindbar)) { _ in
            guard hostWindow?.isKeyWindow == true else { return }
            viewModel.toggleFindbar()
        }
        .onReceive(NotificationCenter.default.publisher(for: .copySelectedPath)) { _ in
            guard hostWindow?.isKeyWindow == true else { return }
            let paths = viewModel.selectedItemsInDisplayOrder().map(\.fullPath)
            guard !paths.isEmpty else { return }
            NSPasteboard.general.clearContents()
            NSPasteboard.general.setString(paths.joined(separator: "\n"), forType: .string)
        }
    }

    private var previewURL: URL? {
        guard let id = viewModel.selectedItemID,
              let item = viewModel.displayItems.first(where: { $0.id == id }) else { return nil }
        return URL(fileURLWithPath: item.fullPath)
    }

    private func updateTabTitle() {
        guard let tabID else { return }
        NotificationCenter.default.post(
            name: .tabSearchTextChanged,
            object: nil,
            userInfo: ["tabID": tabID, "searchText": viewModel.searchText]
        )
    }

    private func updateSearchWindowTitle() {
        guard let window = hostWindow,
              SearchWindowSupport.isSearchWindow(window) else { return }
        SearchWindowSupport.configure(window, searchText: viewModel.searchText)
    }

    private func formattedIndexMemory(_ bytes: UInt64) -> String {
        ByteCountFormatter.string(fromByteCount: Int64(clamping: bytes), countStyle: .memory)
    }

    private func handleEscape() {
        if showHistoryPopover {
            showHistoryPopover = false
            return
        }
        if QLPreviewPanel.sharedPreviewPanelExists() && QLPreviewPanel.shared().isVisible {
            QLPreviewPanel.shared().orderOut(nil)
            if resultListFocused {
                resultListFocused = false
                isSearchFieldFocused = true
            }
            return
        }
        if resultListFocused {
            resultListFocused = false
            isSearchFieldFocused = true
            return
        }
        if !viewModel.searchText.isEmpty {
            viewModel.searchText = ""
            return
        }
        NSApp.hide(nil)
    }
}

private struct WindowReader: NSViewRepresentable {
    var onWindowChange: (NSWindow) -> Void

    final class Coordinator {
        weak var lastWindow: NSWindow?
    }

    func makeCoordinator() -> Coordinator { Coordinator() }

    func makeNSView(context: Context) -> NSView {
        let view = NSView(frame: .zero)
        DispatchQueue.main.async {
            if let window = view.window, context.coordinator.lastWindow !== window {
                context.coordinator.lastWindow = window
                onWindowChange(window)
            }
        }
        return view
    }

    func updateNSView(_ nsView: NSView, context: Context) {
        DispatchQueue.main.async {
            if let window = nsView.window, context.coordinator.lastWindow !== window {
                context.coordinator.lastWindow = window
                onWindowChange(window)
            }
        }
    }
}

private struct ResultHeaderView: View {
    @ObservedObject var viewModel: SearchViewModel
    @ObservedObject private var settings = AppSettings.shared
    @EnvironmentObject private var columnLayout: ResultColumnLayout

    let totalWidth: CGFloat
    @State private var dropTargetColumn: ResultColumn?

    var body: some View {
        let zoom = CGFloat(settings.viewZoomLevel)
        HStack(spacing: ResultColumnLayout.columnSpacing) {
            ForEach(columnLayout.visibleColumns(settings)) { column in
                headerCell(for: column, zoom: zoom)
                    .frame(width: columnLayout.width(column, zoom: zoom), alignment: column.alignment)
                    .resizableColumn(width: columnLayout.widthBinding(column),
                                     range: column.widthRange,
                                     onAutoFit: { autoFitColumn(column) })
            }
        }
        .padding(.horizontal, ResultColumnLayout.rowHorizontalPadding)
        .frame(width: totalWidth, height: 22 * zoom, alignment: .leading)
        .background(Color(nsColor: .controlBackgroundColor))
        .overlay(alignment: .bottom) {
            Rectangle()
                .fill(Color(nsColor: .separatorColor).opacity(0.6))
                .frame(height: 1)
        }
        .contextMenu {
            ForEach(ResultColumn.allCases.filter { $0 != .name }) { column in
                Toggle(column.title, isOn: columnVisibilityBinding(column))
            }
        }
    }

    /// Double-clicking a column's resize handle sizes it to fit its content:
    /// measure the header title and each (capped) row's cell text, then clamp to
    /// the column's allowed width range.
    private func autoFitColumn(_ column: ResultColumn) {
        let zoom = CGFloat(settings.viewZoomLevel)
        let cellFont = NSFont.systemFont(ofSize: 13 * zoom)
        let titleFont = NSFont.systemFont(ofSize: 11 * zoom)
        // Leave room for the sort chevron on sortable columns.
        var maxWidth = (column.title as NSString)
            .size(withAttributes: [.font: titleFont]).width + (column.sortField != nil ? 22 : 8)
        for item in viewModel.displayItems.prefix(2000) {
            let text = column.autoFitText(for: item)
            if text.isEmpty { continue }
            let w = (text as NSString).size(withAttributes: [.font: cellFont]).width
            if w > maxWidth { maxWidth = w }
        }
        let target = maxWidth + 16  // cell horizontal padding allowance
        columnLayout.widths[column] = min(max(target, column.widthRange.lowerBound), column.widthRange.upperBound)
    }

    @ViewBuilder
    private func headerCell(for column: ResultColumn, zoom: CGFloat) -> some View {
        let base = columnContent(for: column, zoom: zoom)
            .overlay(alignment: .leading) {
                // Drop indicator: a bar on the leading edge where the column lands.
                if dropTargetColumn == column {
                    Rectangle()
                        .fill(Color.accentColor)
                        .frame(width: 2)
                }
            }

        if column == .fixedLeading {
            // Name is fixed first and is neither draggable nor a drop target.
            base
        } else {
            base
                .draggable(column.rawValue) {
                    Text(column.title)
                        .font(.system(size: 11 * zoom))
                        .padding(4)
                        .background(Color(nsColor: .controlBackgroundColor))
                }
                .dropDestination(for: String.self) { items, _ in
                    dropTargetColumn = nil
                    guard let raw = items.first, let dragged = ResultColumn(rawValue: raw) else { return false }
                    columnLayout.move(dragged, before: column)
                    return true
                } isTargeted: { targeted in
                    dropTargetColumn = targeted ? column : (dropTargetColumn == column ? nil : dropTargetColumn)
                }
        }
    }

    @ViewBuilder
    private func columnContent(for column: ResultColumn, zoom: CGFloat) -> some View {
        if let field = column.sortField {
            Button {
                viewModel.sortBy(field)
            } label: {
                HStack(spacing: 4) {
                    Text(column.title)
                        .lineLimit(1)
                    if settings.sortField == field {
                        Image(systemName: settings.sortAscending ? "chevron.up" : "chevron.down")
                            .font(.system(size: 9 * zoom))
                    }
                }
                .font(.system(size: 11 * zoom))
                .foregroundColor(.secondary)
                .padding(.horizontal, 5)
                .frame(maxWidth: .infinity, alignment: column.alignment)
                .frame(height: 22 * zoom, alignment: column.alignment)
                .background(settings.sortField == field ? Color.accentColor.opacity(0.10) : Color.clear)
                .contentShape(Rectangle())
            }
            .buttonStyle(.plain)
        } else {
            Text(column.title)
                .lineLimit(1)
                .font(.system(size: 11 * zoom))
                .foregroundColor(.secondary)
                .padding(.horizontal, 5)
                .frame(maxWidth: .infinity, alignment: column.alignment)
                .frame(height: 22 * zoom, alignment: column.alignment)
                .contentShape(Rectangle())
        }
    }

    private func columnVisibilityBinding(_ column: ResultColumn) -> Binding<Bool> {
        switch column {
        case .name:     return .constant(true)
        case .path:     return Binding { settings.showPath } set: { settings.showPath = $0 }
        case .ext:      return Binding { settings.showExtension } set: { settings.showExtension = $0 }
        case .size:     return Binding { settings.showSize } set: { settings.showSize = $0 }
        case .modified: return Binding { settings.showModifiedDate } set: { settings.showModifiedDate = $0 }
        case .accessed: return Binding { settings.showAccessDate } set: { settings.showAccessDate = $0 }
        case .created:  return Binding { settings.showCreationDate } set: { settings.showCreationDate = $0 }
        case .fileType: return Binding { settings.showFileType } set: { settings.showFileType = $0 }
        }
    }
}

/// Bottom status bar summarizing the current selection. For a single file it
/// shows the fields that are currently enabled in the results view, joined with
/// " ｜ "; for a multi-selection it shows the object count and combined size.
private struct SelectionInfoBar: View {
    @ObservedObject var viewModel: SearchViewModel
    @ObservedObject private var settings = AppSettings.shared

    var body: some View {
        let items = viewModel.selectedItemsInDisplayOrder()
        let summaryText = summary(for: items)
        Group {
            if !items.isEmpty {
                HStack(spacing: 0) {
                    Text(summaryText)
                        .font(.callout)
                        .foregroundColor(.secondary)
                        .lineLimit(1)
                        .truncationMode(.middle)
                        .help(summaryText)
                    Spacer(minLength: 0)
                }
                .padding(.horizontal, 12)
                .padding(.vertical, 5)
                .background(Color(nsColor: .controlBackgroundColor))
                .overlay(alignment: .top) {
                    Rectangle()
                        .fill(Color(nsColor: .separatorColor).opacity(0.6))
                        .frame(height: 1)
                }
                .accessibilityIdentifier("selectionInfoBar")
            }
        }
    }

    private func summary(for items: [FileItem]) -> String {
        guard items.count == 1, let item = items.first else {
            let count = L10n.tr("%d objects", items.count)
            let totalSize = items.reduce(UInt64(0)) { $0 + ($1.type == 1 ? $1.size : 0) }
            guard totalSize > 0 else { return count }
            return [count, formatSize(totalSize)].joined(separator: " ｜ ")
        }

        var segments: [String] = [L10n.tr("%d objects", 1)]
        // Modified time is always shown.
        segments.append(formatDate(item.modTime))

        // Creation / access times read live for the single selected file only.
        if settings.showCreationDate || settings.showAccessDate {
            let values = try? URL(fileURLWithPath: item.fullPath)
                .resourceValues(forKeys: [.creationDateKey, .contentAccessDateKey])
            if settings.showCreationDate {
                segments.append(values?.creationDate.map(formatDate) ?? "—")
            }
            if settings.showAccessDate {
                segments.append(values?.contentAccessDate.map(formatDate) ?? "—")
            }
        }
        if settings.showExtension, !item.fileExtension.isEmpty {
            segments.append(item.fileExtension)
        }
        if settings.showSize, item.type == 1, item.size > 0 {
            segments.append(formatSize(item.size))
        }
        if settings.showFileType {
            segments.append(fileTypeDescription(for: item))
        }
        if settings.showPath {
            segments.append(item.path)
        }
        return segments.joined(separator: " ｜ ")
    }

    private func formatSize(_ bytes: UInt64) -> String {
        ByteCountFormatter.string(fromByteCount: Int64(clamping: bytes), countStyle: .file)
    }

    private func formatDate(_ modTime: time_t) -> String {
        Date(timeIntervalSince1970: TimeInterval(modTime))
            .formatted(date: .abbreviated, time: .shortened)
    }

    private func formatDate(_ date: Date) -> String {
        date.formatted(date: .abbreviated, time: .shortened)
    }

    private func fileTypeDescription(for item: FileItem) -> String {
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
}

private struct QuickFilterBar: View {
    @Binding var quickFilter: QuickFilter
    @Binding var pathFilter: String
    @Binding var showPathFilter: Bool

    var body: some View {
        GeometryReader { proxy in
            let showExpandedPathFilter = proxy.size.width >= 820 || showPathFilter || !pathFilter.isEmpty

            HStack(spacing: 8) {
                Text(L10n.tr("Quick filter"))
                    .font(.callout)
                    .foregroundColor(.secondary)
                    .lineLimit(1)

                Picker("", selection: $quickFilter) {
                    ForEach(QuickFilter.allCases) { filter in
                        Text(filter.title).tag(filter)
                    }
                }
                .pickerStyle(.segmented)
                .labelsHidden()
                .help(L10n.tr("Quick filters"))

                Button {
                    NotificationCenter.default.post(name: .rebuildIndex, object: nil)
                } label: {
                    HStack(spacing: 4) {
                        Image(systemName: "arrow.clockwise")
                            .font(.system(size: 12, weight: .semibold))
                        Text(L10n.tr("Rebuild Index"))
                            .font(.callout)
                            .lineLimit(1)
                    }
                    .foregroundColor(.primary)
                    .padding(.horizontal, 8)
                    .frame(height: 26)
                    .background(
                        RoundedRectangle(cornerRadius: 6)
                            .fill(Color(nsColor: .controlBackgroundColor))
                    )
                    .overlay(
                        RoundedRectangle(cornerRadius: 6)
                            .stroke(Color(nsColor: .separatorColor).opacity(0.8))
                    )
                }
                .buttonStyle(.plain)
                .fixedSize(horizontal: true, vertical: false)
                .help(L10n.tr("Rebuild Index"))

                Button {
                    showPathFilter.toggle()
                } label: {
                    Image(systemName: showExpandedPathFilter ? "folder.fill" : "folder")
                        .font(.system(size: 14, weight: .medium))
                }
                .buttonStyle(.borderless)
                .help(L10n.tr("Path filter"))

                if showExpandedPathFilter {
                    HStack(spacing: 6) {
                        Image(systemName: "line.3.horizontal.decrease.circle")
                            .foregroundColor(.secondary)
                        TextField(L10n.tr("Filter by path..."), text: $pathFilter)
                            .textFieldStyle(.plain)
                        if !pathFilter.isEmpty {
                            Button {
                                pathFilter = ""
                            } label: {
                                Image(systemName: "xmark.circle.fill")
                                    .foregroundColor(.secondary)
                            }
                            .buttonStyle(.plain)
                        }
                    }
                    .font(.callout)
                    .padding(.horizontal, 8)
                    .padding(.vertical, 5)
                    .background(
                        RoundedRectangle(cornerRadius: 6)
                            .fill(Color(nsColor: .controlBackgroundColor))
                    )
                    .overlay(
                        RoundedRectangle(cornerRadius: 6)
                            .stroke(Color(nsColor: .separatorColor).opacity(0.7))
                    )
                    .frame(minWidth: 180, idealWidth: 260, maxWidth: 360)
                }
            }
        }
        .frame(height: 30)
    }
}

private struct ColumnResizeHandle: ViewModifier {
    @Binding var width: CGFloat
    let range: ClosedRange<CGFloat>
    var onAutoFit: (() -> Void)? = nil
    @State private var dragStartWidth: CGFloat?
    @State private var isCursorPushed = false

    func body(content: Content) -> some View {
        content.overlay(alignment: .trailing) {
            Rectangle()
                .fill(Color.clear)
                .frame(width: 8)
                .contentShape(Rectangle())
                // Measure the drag in the global (fixed) coordinate space. With
                // the default local space the handle itself shifts as the column
                // resizes, which fed back into the translation and made the other
                // columns jitter while dragging. The small minimum distance also
                // lets a double-click pass through to auto-fit.
                .gesture(
                    DragGesture(minimumDistance: 3, coordinateSpace: .global)
                        .onChanged { value in
                            let start = dragStartWidth ?? width
                            dragStartWidth = start
                            width = min(max(start + value.translation.width, range.lowerBound), range.upperBound)
                        }
                        .onEnded { _ in
                            dragStartWidth = nil
                        }
                )
                .onTapGesture(count: 2) { onAutoFit?() }
                .onHover { hovering in
                    if hovering, !isCursorPushed {
                        NSCursor.resizeLeftRight.push()
                        isCursorPushed = true
                    } else if !hovering, isCursorPushed {
                        NSCursor.pop()
                        isCursorPushed = false
                    }
                }
        }
    }
}

private extension View {
    func resizableColumn(width: Binding<CGFloat>, range: ClosedRange<CGFloat>, onAutoFit: (() -> Void)? = nil) -> some View {
        modifier(ColumnResizeHandle(width: width, range: range, onAutoFit: onAutoFit))
    }
}
