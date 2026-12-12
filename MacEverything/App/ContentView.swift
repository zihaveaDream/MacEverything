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
    @ObservedObject var viewModel: SearchViewModel
    let isSelected: Bool
    @State private var needsIndexRefresh = false
    @StateObject private var columnLayout = ResultColumnLayout()
    @ObservedObject private var service: SearchServiceModel
    @ObservedObject private var searchOptions = SearchOptions.shared
    @ObservedObject private var settings = AppSettings.shared
    @State private var scrollViewID = 0
    @State private var hostWindow: NSWindow?
    @State private var isSearchFieldFocused = false
    @State private var resultListFocused = false
    @State private var showPathFilter = false
    @State private var showHistoryPopover = false
    @State private var showDatabaseDetails = false

    init(viewModel: SearchViewModel, isSelected: Bool) {
        self.viewModel = viewModel
        self.isSelected = isSelected
        self.service = viewModel.service
    }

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
                    acceptsFocus: isSelected,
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
                        if SearchInput.normalized(viewModel.searchText).isEmpty && viewModel.displayItems.isEmpty {
                            showHistoryPopover = settings.searchHistoryEnabled
                            return settings.searchHistoryEnabled
                        }
                        guard !viewModel.isSearching,
                              viewModel.isContentSearch ? !viewModel.contentResults.isEmpty : !viewModel.displayItems.isEmpty else { return false }
                        resultListFocused = true
                        return true
                    },
                    onEscape: {
                        handleEscape()
                    }
                )
                .frame(height: 36)
                .onChange(of: viewModel.searchText) {
                    updateSearchWindowTitle()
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
                .accessibilityLabel(L10n.tr("Search History"))
                .disabled(!settings.searchHistoryEnabled)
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
                        resultListFocused = false
                        isSearchFieldFocused = true
                    } label: {
                        Image(systemName: "xmark.circle.fill")
                            .font(.system(size: 18))
                            .foregroundColor(.secondary)
                    }
                    .buttonStyle(.plain)
                    .accessibilityIdentifier("clearButton")
                    .accessibilityLabel(L10n.tr("Clear search"))
                    .help(L10n.tr("Clear search"))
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

            databaseSelector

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
                            Text(L10n.tr("Result limit reached (%d)", viewModel.isContentSearch ? min(settings.maxResults, 200) : settings.maxResults))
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
            } else if viewModel.awaitingSubmission {
                searchStateMessage(L10n.tr("Press Return to search"), symbol: "return")
            } else if viewModel.showsSearchProgress {
                VStack(spacing: 12) {
                    Spacer()
                    ProgressView().controlSize(.large)
                    Text(L10n.tr("Searching...")).foregroundStyle(.secondary)
                    Spacer()
                }
                .accessibilityIdentifier("searchInProgress")
            } else if viewModel.isContentSearch {
                // Content search results
                if !settings.contentIndexingEnabled {
                    searchStateMessage(L10n.tr("Enable content indexing in Settings to search file contents."), symbol: "doc.text.magnifyingglass")
                } else if !viewModel.contentSearchAvailableForSelection {
                    VStack(spacing: 10) {
                        Spacer()
                        Image(systemName: "externaldrive")
                            .font(.system(size: 32))
                        Text(L10n.tr("This disk supports filename search"))
                            .font(.headline)
                        Text(L10n.tr("Content search is available in the This Mac database. Remove infile: to search this disk's saved filenames."))
                            .multilineTextAlignment(.center)
                            .font(.callout)
                        Spacer()
                    }
                    .foregroundStyle(.secondary)
                    .padding(.horizontal, 32)
                } else if viewModel.contentResults.isEmpty && !viewModel.contentKeyword.isEmpty && service.scanComplete {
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
                    ScrollViewReader { scrollProxy in
                    ScrollView {
                        LazyVStack(spacing: 0) {
                            ForEach(viewModel.contentResults) { item in
                                ContentResultRow(item: item, hints: viewModel.highlightHints,
                                    isSelected: viewModel.selectedItemID == item.id,
                                    onSelect: {
                                        viewModel.selectContent(item)
                                        resultListFocused = true
                                        isSearchFieldFocused = false
                                    },
                                    onDelete: {
                                        viewModel.removeContentItem(id: item.id)
                                    })
                                    .padding(.horizontal, 8)
                                    .padding(.vertical, 2)
                                    .disabled(viewModel.isSearching)
                                    .allowsHitTesting(!viewModel.isSearching)
                            }
                        }
                    }
                    .id(scrollViewID)
                    .accessibilityIdentifier("contentResultsList")
                    .background(resultKeyHandler)
                    .onChange(of: viewModel.selectedItemID) {
                        if let id = viewModel.selectedItemID { scrollProxy.scrollTo(id) }
                    }
                    }

                    if viewModel.totalMatches > 0 {
                        HStack {
                            Spacer()
                            Text(viewModel.resultLimitReached
                                 ? L10n.tr("Content result limit reached; narrow your search.")
                                 : L10n.tr("%d content matches", viewModel.contentResults.count))
                                .font(.callout)
                                .foregroundColor(.secondary)
                                .padding(8)
                            Spacer()
                        }
                        .background(Color(nsColor: .controlBackgroundColor))
                    }
                }
            } else if viewModel.displayItems.isEmpty && !SearchInput.normalized(viewModel.searchText).isEmpty && service.scanComplete {
                VStack {
                    Spacer()
                    Text(L10n.tr("No results found"))
                        .foregroundColor(.secondary)
                        .accessibilityIdentifier("noResultsLabel")
                    Text(L10n.tr("Try another term, or clear active filters."))
                        .font(.callout)
                        .foregroundStyle(.secondary)
                    if viewModel.quickFilter != .all || !viewModel.pathFilter.isEmpty || !viewModel.findbarFilter.isEmpty {
                        Button(L10n.tr("Clear filters")) {
                            viewModel.pathFilter = ""
                            viewModel.findbarFilter = ""
                            viewModel.onFindbarFilterChanged()
                            viewModel.quickFilter = .all
                        }
                    }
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
                                            .disabled(viewModel.isSearching)
                                            .allowsHitTesting(!viewModel.isSearching)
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
                            .background(resultKeyHandler)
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

                if (viewModel.showingRecent && !viewModel.displayItems.isEmpty) || viewModel.totalMatches > 0 {
                    HStack {
                        Spacer()
                        Text(viewModel.showingRecent
                             ? L10n.tr("Recent changes: showing %d of %d items", viewModel.displayItems.count, viewModel.recentItemCount)
                             : (viewModel.resultLimitReached
                                ? L10n.tr("Result %d, total results limited to %d; add search terms.", viewModel.displayItems.count, Int(settings.maxResults))
                                : L10n.tr("Showing %d of %d results", viewModel.displayItems.count, viewModel.totalMatches)))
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
            isSearchFieldFocused = isSelected
        }
        .onChange(of: isSelected) {
            resultListFocused = false
            isSearchFieldFocused = isSelected
            if isSelected {
                if needsIndexRefresh {
                    needsIndexRefresh = false
                    viewModel.refreshForServiceUpdate()
                }
                updateSearchWindowTitle()
            } else {
                showHistoryPopover = false
            }
        }
        .onReceive(NotificationCenter.default.publisher(for: SearchHistoryStore.didClear)) { _ in
            viewModel.onHistoryCleared()
            showHistoryPopover = false
        }
        .onReceive(NotificationCenter.default.publisher(for: .clearContentIndex)) { _ in
            viewModel.clearContentResults()
        }
        .onReceive(NotificationCenter.default.publisher(for: .searchServiceDidRefresh)) { _ in
            if isSelected { viewModel.refreshForServiceUpdate() }
            else if !needsIndexRefresh { needsIndexRefresh = true }
        }
        .onChange(of: settings.recentItemsLimit) {
            viewModel.onRecentDisplaySettingsChanged()
            scrollViewID += 1
        }
        .onChange(of: settings.startupDisplayMode) {
            viewModel.onRecentDisplaySettingsChanged()
            scrollViewID += 1
        }
        .onChange(of: viewModel.quickFilter) {
            viewModel.onQuickFilterChanged()
        }
        .onChange(of: viewModel.pathFilter) {
            viewModel.onPathFilterChanged()
        }
        .onChange(of: viewModel.selectedDatabaseID) {
            viewModel.onDatabaseSelectionChanged()
            scrollViewID += 1
        }
        .onReceive(NotificationCenter.default.publisher(for: NSApplication.didBecomeActiveNotification)) { _ in
            viewModel.onWindowFocusChanged(true)
            guard isSelected, hostWindow?.isKeyWindow == true else { return }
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
            guard isSelected, hostWindow?.isKeyWindow == true else { return }
            viewModel.toggleFindbar()
        }
        .onReceive(NotificationCenter.default.publisher(for: .copySelectedPath)) { _ in
            guard isSelected, hostWindow?.isKeyWindow == true, !viewModel.isSearching else { return }
            let paths = viewModel.selectedItemsInDisplayOrder().map(\.fullPath)
            guard !paths.isEmpty else { return }
            NSPasteboard.general.clearContents()
            NSPasteboard.general.setString(paths.joined(separator: "\n"), forType: .string)
        }
    }

    private var previewURL: URL? {
        guard !viewModel.isSearching else { return nil }
        if viewModel.isContentSearch { return viewModel.selectedContentItem.map { URL(fileURLWithPath: $0.filePath) } }
        guard let id = viewModel.selectedItemID,
              let item = viewModel.displayItems.first(where: { $0.id == id }),
              IndexedFileAccess.isAvailable(item, databases: service.indexDatabases) else { return nil }
        return URL(fileURLWithPath: item.fullPath)
    }

    private func searchStateMessage(_ text: String, symbol: String) -> some View {
        VStack(spacing: 12) {
            Spacer()
            Image(systemName: symbol).font(.system(size: 30))
            Text(text).multilineTextAlignment(.center)
            Spacer()
        }
        .foregroundStyle(.secondary)
        .padding(.horizontal, 32)
        .frame(maxWidth: .infinity)
    }

    private var resultKeyHandler: some View {
        ResultListKeyHandler(
            viewModel: viewModel, wantsFocus: $resultListFocused,
            acceptsFocus: isSelected,
            onReturnFocusToSearch: {
                resultListFocused = false
                isSearchFieldFocused = true
            },
            onEscape: { handleEscape() },
            onForwardCharacter: { chars in
                resultListFocused = false
                viewModel.searchText += chars
                isSearchFieldFocused = true
            }
        ).frame(width: 0, height: 0)
    }

    private var databaseSelector: some View {
        HStack(spacing: 8) {
            Image(systemName: "externaldrive")
                .foregroundStyle(.secondary)
            Picker(L10n.tr("Search database"), selection: $viewModel.selectedDatabaseID) {
                Text(L10n.tr("All databases")).tag("")
                ForEach(service.indexDatabases, id: \.identifier) { database in
                    Text(databaseMenuLabel(database))
                        .tag(database.identifier)
                }
            }
            .pickerStyle(.menu)
            .labelsHidden()
            .frame(minWidth: 260, idealWidth: 360, maxWidth: 420, alignment: .leading)
            .layoutPriority(1)
            .accessibilityLabel(L10n.tr("Search database"))
            .accessibilityIdentifier("databaseSelector")
            Text(viewModel.isContentSearch
                 ? L10n.tr("Content search: This Mac")
                 : L10n.tr("Offline = disconnected; saved filenames remain searchable"))
                .font(.caption)
                .foregroundStyle(.secondary)
                .lineLimit(1)
            Spacer(minLength: 0)
            Button {
                showDatabaseDetails.toggle()
            } label: {
                Label(L10n.tr("Manage Databases"), systemImage: "externaldrive.badge.minus")
            }
            .buttonStyle(.borderless)
            .popover(isPresented: $showDatabaseDetails) {
                databaseDetails
            }
        }
        .controlSize(.small)
        .padding(.horizontal, 12)
        .padding(.top, 8)
        .padding(.bottom, viewModel.isContentSearch ? 8 : 0)
        .frame(maxWidth: .infinity, alignment: .leading)
    }

    private func databaseStatus(_ database: MEIndexDatabase) -> String {
        if database.syncing { return L10n.tr("Syncing...") }
        if database.identifier == "local" { return L10n.tr("Available") }
        return database.online ? L10n.tr("Mounted") : L10n.tr("Disconnected (saved index)")
    }

    private func databaseKind(_ database: MEIndexDatabase) -> String {
        if database.identifier == "local" { return L10n.tr("Local index") }
        return database.imagePath.isEmpty ? L10n.tr("Disk index") : L10n.tr("Disk image")
    }

    private func databaseMenuLabel(_ database: MEIndexDatabase) -> String {
        var name = database.identifier == "local" ? L10n.tr("This Mac") : database.name
        if service.indexDatabases.filter({ $0.name == database.name }).count > 1 {
            name += " [\(database.identifier.prefix(8))]"
        }
        return L10n.tr("%@ · %@ · %d items · %@", name, databaseKind(database),
                       Int(database.recordCount), databaseStatus(database))
    }

    private var databaseDetails: some View {
        VStack(alignment: .leading, spacing: 12) {
            Text(L10n.tr("Manage Databases")).font(.headline)
            Text(L10n.tr("Each physical disk has its own saved file index. Mounted disk images such as DMG installers are ignored and do not create databases. Different disk IDs remain separate even when their names match."))
            Text(L10n.tr("Mounted means the disk is connected. Disconnected means only its saved index is available; reconnect it to open files. Item counts include files and folders."))
                .foregroundStyle(.secondary)
            Text(L10n.tr("Only disconnected databases can be deleted. Eject a mounted disk first."))
                .foregroundStyle(.secondary)
            Divider()
            ScrollView {
                VStack(alignment: .leading, spacing: 14) {
                    ForEach(service.indexDatabases, id: \.identifier) { database in
                        HStack(alignment: .top, spacing: 12) {
                            VStack(alignment: .leading, spacing: 4) {
                                Text(databaseMenuLabel(database)).fontWeight(.medium)
                                Text(L10n.tr("Last mount location: %@", database.mountPath))
                                if !database.imagePath.isEmpty {
                                    Text(L10n.tr("Image file: %@", database.imagePath))
                                } else if database.identifier != "local" {
                                    Text(L10n.tr("Image source was not recorded; the name alone does not identify the disk type."))
                                        .foregroundStyle(.secondary)
                                }
                                Text(L10n.tr("Disk ID: %@", database.identifier)).foregroundStyle(.secondary)
                            }
                            .frame(maxWidth: .infinity, alignment: .leading)
                            if database.identifier != "local" {
                                Button(role: .destructive) {
                                    confirmDatabaseDeletion(database)
                                } label: {
                                    Image(systemName: "trash")
                                }
                                .buttonStyle(.borderless)
                                .disabled(database.online || database.syncing)
                                .help(database.online || database.syncing
                                      ? L10n.tr("Eject this disk before deleting its database.")
                                      : L10n.tr("Delete Database"))
                            }
                        }
                        .textSelection(.enabled)
                    }
                }
                .frame(maxWidth: .infinity, alignment: .leading)
            }
            .frame(maxHeight: 280)
        }
        .font(.caption)
        .padding(16)
        .frame(width: 460)
    }

    private func confirmDatabaseDeletion(_ database: MEIndexDatabase) {
        guard database.identifier != "local", !database.online, !database.syncing else { return }
        let alert = NSAlert()
        alert.alertStyle = .warning
        alert.messageText = L10n.tr("Delete “%@” Database?", database.name)
        alert.informativeText = L10n.tr("This permanently removes the saved filename index. It does not delete files from the disk.")
        alert.addButton(withTitle: L10n.tr("Delete"))
        alert.addButton(withTitle: L10n.tr("Cancel"))
        guard alert.runModal() == .alertFirstButtonReturn else { return }
        service.deleteDatabase(database.identifier) { success in
            guard !success else { return }
            let failure = NSAlert()
            failure.alertStyle = .warning
            failure.messageText = L10n.tr("Could Not Delete Database")
            failure.informativeText = L10n.tr("The database may have reconnected or is still synchronizing. Eject the disk and try again.")
            failure.runModal()
        }
    }

    private func updateSearchWindowTitle() {
        guard isSelected, let window = hostWindow,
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
        if item.online && (settings.showCreationDate || settings.showAccessDate),
           IndexedFileAccess.validate([item], showAlert: false) {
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
        if item.databaseID != "local" {
            segments.append(item.online ? item.databaseName : L10n.tr("%@ · Offline", item.databaseName))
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
