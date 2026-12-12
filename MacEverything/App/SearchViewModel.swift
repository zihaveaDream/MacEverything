import Foundation
import Combine
import AppKit
import os

struct FileItem: Identifiable {
    let id: String      // database + path-based stable ID
    let index: UInt32   // engine index for record lookup
    let name: String
    let path: String
    let type: UInt8
    let size: UInt64
    let modTime: time_t
    let databaseID: String
    let databaseName: String
    let online: Bool

    var fullPath: String {
        (path as NSString).appendingPathComponent(name)
    }

    var fileExtension: String {
        if type == 2 { return "" }
        let ext = (name as NSString).pathExtension.lowercased()
        if ext.isEmpty, name.hasSuffix(".app") { return "app" }
        return ext
    }
}

/// Check the current volume identity before touching a path: another disk may
/// have appeared at the same mount point since these search results were read.
@MainActor
enum IndexedFileAccess {
    static func isAvailable(_ item: FileItem, databases: [MEIndexDatabase]) -> Bool {
        guard item.online,
              let database = databases.first(where: { $0.identifier == item.databaseID }),
              database.online else { return false }
        if database.identifier == "local" { return true }
        let root = database.mountPath
        return !root.isEmpty && (item.fullPath == root || item.fullPath.hasPrefix(root + "/"))
    }

    static func validate(_ items: [FileItem], showAlert: Bool = true) -> Bool {
        guard !items.isEmpty else { return true }
        let databases = MacSearchBridge.shared().indexDatabases()
        // The catalog updates asynchronously. Check the actual mounted volume
        // for user actions so a newly attached same-name disk cannot substitute.
        var verifiedVolumes: [String: Bool] = ["local": true]
        func mountedIdentityMatches(_ item: FileItem) -> Bool {
            if let verified = verifiedVolumes[item.databaseID] { return verified }
            guard let database = databases.first(where: { $0.identifier == item.databaseID }) else { return false }
            let verified = MacSearchBridge.shared().isDatabaseAvailable(database.identifier)
            verifiedVolumes[item.databaseID] = verified
            return verified
        }
        guard let unavailable = items.first(where: { !isAvailable($0, databases: databases) || !mountedIdentityMatches($0) }) else {
            return true
        }
        if showAlert {
            let alert = NSAlert()
            alert.messageText = L10n.tr("Disk is offline")
            alert.informativeText = L10n.tr("Connect %@ and refresh the search to open or change its files. Its saved index is still searchable.", unavailable.databaseName)
            alert.addButton(withTitle: L10n.tr("OK"))
            alert.runModal()
        }
        return false
    }
}

enum QuickFilter: String, CaseIterable, Identifiable {
    case all
    case files
    case folders
    case apps
    case documents
    case images
    case code
    case archives

    var id: String { rawValue }

    var title: String {
        switch self {
        case .all: return L10n.tr("All")
        case .files: return L10n.tr("Files")
        case .folders: return L10n.tr("Folders")
        case .apps: return L10n.tr("Apps")
        case .documents: return L10n.tr("Docs")
        case .images: return L10n.tr("Images")
        case .code: return L10n.tr("Code")
        case .archives: return L10n.tr("Archives")
        }
    }

    var queryToken: String? {
        switch self {
        case .all: return nil
        case .files: return "type:file"
        case .folders: return "type:folder"
        case .apps: return "ext:app"
        case .documents: return "doc:"
        case .images: return "pic:"
        case .code: return "ext:swift;h;m;mm;cpp;c;hpp;rs;go;py;js;ts;tsx;jsx;java;kt;rb;php;sh;zsh;json;xml;yml;yaml;toml;sql;css;scss;html"
        case .archives: return "zip:"
        }
    }
}

struct ContentFileItem: Identifiable {
    let id: String      // stable ID: filePath + ":" + matchOffset
    let fileName: String
    let filePath: String
    let snippet: String
    let matchOffset: UInt32
    let fileType: UInt8
}

/// Immutable inputs for post-query work. Sort lightweight array indices so
/// comparisons do not copy entire rows or repeatedly derive display strings.
private struct FilePresentation: Equatable {
    let field: SortField
    let ascending: Bool
    let path: String
    let find: String

    var requiresWork: Bool { field != .relevance || !path.isEmpty || !find.isEmpty }

    func apply(to items: [FileItem]) throws -> [FileItem] {
        var order: [Int] = []
        order.reserveCapacity(items.count)
        var keys: [String] = []
        if field == .path || field == .ext { keys.reserveCapacity(items.count) }
        for (i, item) in items.enumerated() {
            if i.isMultiple(of: 128) { try Task.checkCancellation() }
            if field == .path { keys.append(item.fullPath) }
            if field == .ext { keys.append(item.fileExtension) }
            if !find.isEmpty && !item.name.localizedCaseInsensitiveContains(find) { continue }
            if !path.isEmpty && !(field == .path ? keys[i] : item.fullPath).localizedCaseInsensitiveContains(path) {
                continue
            }
            order.append(i)
        }
        if field != .relevance {
            var comparisons = 0
            try order.sort { l, r in
                comparisons += 1
                if comparisons.isMultiple(of: 128) { try Task.checkCancellation() }
                let lhs = items[l], rhs = items[r]
                if field != .path && (lhs.type == 2) != (rhs.type == 2) { return lhs.type == 2 }
                let result: ComparisonResult
                switch field {
                case .relevance: result = .orderedSame
                case .name: result = lhs.name.localizedCaseInsensitiveCompare(rhs.name)
                case .ext, .path: result = keys[l].localizedCaseInsensitiveCompare(keys[r])
                case .size:
                    result = lhs.size == rhs.size ? .orderedSame : (lhs.size < rhs.size ? .orderedAscending : .orderedDescending)
                case .modified:
                    result = lhs.modTime == rhs.modTime ? .orderedSame : (lhs.modTime < rhs.modTime ? .orderedAscending : .orderedDescending)
                }
                if result == .orderedSame {
                    let fallback = (lhs.path + "/" + lhs.name).localizedCaseInsensitiveCompare(rhs.path + "/" + rhs.name)
                    return fallback == .orderedAscending
                }
                return ascending ? result == .orderedAscending : result == .orderedDescending
            }
        }
        try Task.checkCancellation()
        return order.map { items[$0] }
    }
}

nonisolated private func fileItem(from result: MEFileResult) -> FileItem {
    // Read each bridged string once.
    let database = result.databaseID
    let name = result.name
    let path = result.path
    let fullPath = (path as NSString).appendingPathComponent(name)
    return FileItem(
        id: database + ":" + fullPath, index: 0, name: name, path: path,
        type: result.type, size: result.size, modTime: result.modTime,
        databaseID: database, databaseName: result.databaseName, online: result.online
    )
}

nonisolated private func isAllowedContentSearchPath(
    _ path: String,
    standardizedRoots: [String],
    standardizedExcluded: [String]
) -> Bool {
    let standardizedPath = URL(fileURLWithPath: path).standardizedFileURL.path
    let insideRoot = standardizedRoots.isEmpty || standardizedRoots.contains { root in
        SearchInput.contains(path: standardizedPath, in: root)
    }
    guard insideRoot else { return false }

    for excluded in standardizedExcluded {
        if SearchInput.contains(path: standardizedPath, in: excluded) {
            return false
        }
    }
    return true
}

@MainActor
final class SearchServiceModel: ObservableObject {
    static let shared = SearchServiceModel()

    @Published var isScanning: Bool = false
    @Published var scanComplete: Bool = false
    @Published var totalRecords: UInt32 = 0
    @Published var indexMemoryBytes: UInt64 = 0
    @Published var isMonitoring: Bool = false
    @Published var scannedCount: UInt64 = 0
    @Published var isLoadingIndex: Bool = false
    @Published var isContentIndexing: Bool = false
    @Published var contentIndexProgress: (indexed: UInt32, total: UInt32)?
    @Published var contentIndexedCount: UInt32 = 0
    @Published var contentIndexStorageBytes: UInt64 = 0
    @Published var isSyncing: Bool = false
    @Published var indexDatabases: [MEIndexDatabase] = []

    private let bridge = MacSearchBridge.shared()
    private let settings = AppSettings.shared
    private var indexChangeTask: Task<Void, Never>?
    private var notificationObservers: [NSObjectProtocol] = []
    let refreshThrottle = IndexRefreshThrottle()

    private static let indexChangeThrottleNs: UInt64 = 200_000_000
    private var memoryTask: Task<Void, Never>?
    private var lastMemorySample: UInt64?

    // A memory breakdown visits the full set of posting lists. Keep it off
    // the UI thread and independent from the short result refresh interval.
    private func refreshMemory(force: Bool = false) {
        let now = DispatchTime.now().uptimeNanoseconds
        if !force, let lastMemorySample, now - lastMemorySample < 5_000_000_000 { return }
        memoryTask?.cancel()
        lastMemorySample = now
        let bridge = self.bridge
        memoryTask = Task.detached(priority: .utility) { [weak self] in
            guard !Task.isCancelled else { return }
            let bytes = bridge.indexMemoryApproxBytes()
            await MainActor.run { [weak self] in
                guard let self, !Task.isCancelled, self.indexMemoryBytes != bytes else { return }
                self.indexMemoryBytes = bytes
            }
        }
    }

    init(startImmediately: Bool = true) {
        guard startImmediately else { return }
        notificationObservers.append(NotificationCenter.default.addObserver(forName: .rebuildIndex, object: nil, queue: .main) { [weak self] _ in
            Task { @MainActor in
                self?.rebuildIndex()
            }
        })
        notificationObservers.append(NotificationCenter.default.addObserver(forName: .rebuildContentIndex, object: nil, queue: .main) { [weak self] _ in
            Task { @MainActor in
                self?.rebuildContentIndex()
            }
        })
        notificationObservers.append(NotificationCenter.default.addObserver(forName: .clearContentIndex, object: nil, queue: .main) { [weak self] _ in
            Task { @MainActor in
                self?.clearContentIndex()
            }
        })
        startIncremental()
    }

    func startIncremental() {
        isLoadingIndex = true
        isScanning = true
        scannedCount = 0

        bridge.onScanProgress = { [weak self] fileCount, dirCount in
            Task { @MainActor in
                self?.isLoadingIndex = false
                self?.scannedCount = fileCount + dirCount
            }
        }

        bridge.onContentIndexProgress = { [weak self] indexed, total in
            Task { @MainActor in
                guard let self else { return }
                guard self.settings.contentIndexingEnabled else { return }
                self.isContentIndexing = true
                self.contentIndexProgress = (indexed, total)
            }
        }

        bridge.onContentIndexComplete = { [weak self] totalIndexed in
            Task { @MainActor in
                guard let self else { return }
                self.isContentIndexing = false
                self.contentIndexProgress = nil
                self.contentIndexedCount = totalIndexed
                self.refreshContentIndexInfo()
                NotificationCenter.default.post(name: .searchServiceDidRefresh, object: nil)
            }
        }

        bridge.onIndexChanged = { [weak self] in
            Task { @MainActor in
                self?.onIndexChanged()
            }
        }

        isContentIndexing = false
        contentIndexProgress = nil
        applyRuntimeConfiguration()
        refreshContentIndexInfo()

        bridge.startIncremental(from: "/",
                                cachePath: SearchViewModel.cachePath,
                                walPath: SearchViewModel.walPath) { [weak self] count, _ in
            Task { @MainActor in
                guard let self else { return }
                self.totalRecords = count
                self.refreshMemory(force: true)
                self.isScanning = false
                self.isLoadingIndex = false
                self.scanComplete = true
                self.isMonitoring = self.bridge.isMonitoring
                self.isSyncing = self.bridge.isSyncing
                self.indexDatabases = self.bridge.indexDatabases()
                self.refreshContentIndexInfo()
                NotificationCenter.default.post(name: .searchServiceDidRefresh, object: nil)
            }
        }
    }

    func applyRuntimeConfiguration() {
        let snapshot = settings.snapshot
        bridge.setContentMaxFileSize(UInt64(snapshot.contentMaxFileSizeMB * 1024 * 1024))
        bridge.updateConfiguration(
            withScanRoots: snapshot.indexRoots,
            excludedPaths: snapshot.excludedPaths,
            excludedPatterns: snapshot.excludedPatterns,
            contentRoots: snapshot.contentIndexRoots,
            contentExcludedPaths: snapshot.contentExcludedPaths,
            includeHidden: snapshot.indexHiddenFiles,
            includeSystem: snapshot.indexSystemFiles,
            includeAppBundleContents: snapshot.indexAppBundleContents,
            realtimeMonitoring: snapshot.refreshMode == .realtime,
            contentIndexingEnabled: snapshot.contentIndexingEnabled,
            automaticMaintenanceEnabled: snapshot.automaticMaintenanceEnabled,
            enablePinyinInitials: snapshot.enablePinyinInitials,
            enablePathSearchAcceleration: snapshot.enablePathSearchAcceleration,
            httpPort: snapshot.httpServerEnabled ? UInt16(snapshot.httpPort) : UInt16(0)
        )
    }

    func rebuildIndex() {
        guard !isScanning else { return }
        memoryTask?.cancel()
        lastMemorySample = nil
        scanComplete = false
        isLoadingIndex = false
        totalRecords = 0
        indexMemoryBytes = 0
        isMonitoring = false
        isSyncing = false

        isScanning = true
        scannedCount = 0
        applyRuntimeConfiguration()
        bridge.startScan(from: "/") { [weak self] count in
            Task { @MainActor in
                guard let self else { return }
                self.totalRecords = count
                self.isScanning = false
                self.isLoadingIndex = false
                self.scanComplete = true
                self.performIndexRefresh()
            }
        }
        NotificationCenter.default.post(name: .searchServiceDidRefresh, object: nil)
    }

    func rebuildContentIndex() {
        applyRuntimeConfiguration()
        isContentIndexing = settings.contentIndexingEnabled
        contentIndexProgress = nil
        DispatchQueue.global(qos: .utility).async { [bridge] in
            bridge.rebuildContentIndex()
        }
    }

    func clearContentIndex() {
        isContentIndexing = false
        contentIndexProgress = nil
        contentIndexedCount = 0
        contentIndexStorageBytes = 0
        DispatchQueue.global(qos: .utility).async { [bridge] in
            bridge.clearContentIndex()
        }
        NotificationCenter.default.post(name: .searchServiceDidRefresh, object: nil)
    }

    func deleteDatabase(_ identifier: String, completion: @escaping (Bool) -> Void) {
        bridge.deleteIndexDatabase(identifier) { [weak self] success in
            Task { @MainActor in
                self?.performIndexRefresh()
                completion(success)
            }
        }
    }

    func refreshContentIndexInfo() {
        let fileManager = FileManager.default
        let paths = [SearchViewModel.contentIndexPath, SearchViewModel.contentWalPath]
        var total: UInt64 = 0
        for path in paths {
            guard let attrs = try? fileManager.attributesOfItem(atPath: path),
                  let size = attrs[.size] as? NSNumber else { continue }
            total += size.uint64Value
        }
        let count = bridge.contentIndexedFileCount()
        if contentIndexedCount != count { contentIndexedCount = count }
        if contentIndexStorageBytes != total { contentIndexStorageBytes = total }
    }

    func onWindowFocusChanged(_ focused: Bool) {
        if refreshThrottle.focusChanged(focused) {
            performIndexRefresh()
            scheduleCooldown()
        }
    }

    private func onIndexChanged() {
        let databases = bridge.indexDatabases()
        let availabilityChanged = !databases.elementsEqual(indexDatabases) { a, b in
            a.identifier == b.identifier && a.name == b.name && a.mountPath == b.mountPath && a.online == b.online
        }
        let refreshAllowed = refreshThrottle.indexChanged()
        if availabilityChanged || refreshAllowed {
            // Disk attachment changes must reach the UI immediately, including
            // when the window was unfocused and ordinary file changes throttled.
            performIndexRefresh(databases)
        }
        if refreshAllowed {
            scheduleCooldown()
        }
    }

    private func scheduleCooldown() {
        indexChangeTask?.cancel()
        indexChangeTask = Task { @MainActor [weak self] in
            try? await Task.sleep(nanoseconds: Self.indexChangeThrottleNs)
            guard let self, !Task.isCancelled else { return }
            self.indexChangeTask = nil
            if self.refreshThrottle.cooldownExpired() {
                self.performIndexRefresh()
                self.scheduleCooldown()
            }
        }
    }

    private func performIndexRefresh(_ snapshot: [MEIndexDatabase]? = nil) {
        let databases = snapshot ?? bridge.indexDatabases()
        let count = UInt32(clamping: databases.reduce(UInt64(0)) { $0 + UInt64($1.recordCount) })
        if totalRecords != count { totalRecords = count }
        let monitoring = bridge.isMonitoring
        let syncing = bridge.isSyncing
        let syncFinished = isSyncing && !syncing
        if isMonitoring != monitoring { isMonitoring = monitoring }
        if isSyncing != syncing { isSyncing = syncing }
        if !databases.elementsEqual(indexDatabases, by: { a, b in
            a.identifier == b.identifier && a.name == b.name && a.mountPath == b.mountPath &&
            a.online == b.online && a.syncing == b.syncing && a.recordCount == b.recordCount &&
            a.imagePath == b.imagePath
        }) { indexDatabases = databases }
        refreshMemory(force: syncFinished)
        refreshContentIndexInfo()
        NotificationCenter.default.post(name: .searchServiceDidRefresh, object: nil)
    }
}

@MainActor
class SearchViewModel: ObservableObject {
    @Published var searchText: String = "" {
        didSet {
            guard searchText != oldValue else { return }
            onSearchTextChanged()
        }
    }

    var tabTitle: String {
        let query = SearchInput.normalized(searchText)
        guard !query.isEmpty else { return L10n.tr("New Tab") }
        return query.count > 24 ? String(query.prefix(24)) + "..." : query
    }
    @Published var displayItems: [FileItem] = []
    @Published private var resultCount: Int = 0
    // Recent items are a bounded default list, not matches from a search.
    // Derive this at the presentation boundary so sorting, filtering and
    // deletion cannot accidentally publish the recent-list size as matches.
    var totalMatches: Int {
        guard !showingRecent, !SearchInput.normalized(searchText).isEmpty else { return 0 }
        return resultCount
    }
    var recentItemCount: Int { showingRecent ? resultCount : 0 }
    @Published var resultLimitReached: Bool = false
    @Published var queryTimeMs: Double = 0
    @Published var isLoadingMore: Bool = false
    @Published private(set) var isSearching = false
    // Keep a completed page visible while the exact same query refreshes.
    // isSearching still tracks the entire operation, including background sorting.
    @Published private var refreshingVisibleResults = false
    var showsSearchProgress: Bool { isSearching && !refreshingVisibleResults }
    @Published private(set) var awaitingSubmission = false
    @Published var showingRecent: Bool = false
    @Published var isContentSearch: Bool = false
    @Published var contentResults: [ContentFileItem] = []
    @Published var ghostSuggestion: String? = nil
    @Published var selectedItemID: String? = nil
    @Published var selectedItemIDs: Set<String> = []
    @Published var selectionAnchorID: String? = nil
    @Published var renameRequestedItemID: String? = nil
    @Published var quickFilter: QuickFilter = .all
    @Published var pathFilter: String = ""
    @Published var findbarFilter: String = ""
    @Published var showFindbar: Bool = false
    @Published var selectedDatabaseID: String = ""

    @Published var highlightHints: [HighlightHint] = []

    private let bridge: MacSearchBridge
    let service: SearchServiceModel
    private let settings = AppSettings.shared
    let historyStore = SearchHistoryStore {
        let settings = AppSettings.shared
        return (settings.searchHistoryEnabled, settings.searchHistoryLimit)
    }
    private let searchOptions = SearchOptions.shared
    private var searchTask: Task<Void, Never>?
    private var recentTask: Task<Void, Never>?
    private var activeQueryTask: Task<Void, Never>?
    private var presentationTask: Task<Void, Never>?
    private var refreshPending = false
    private var settledTask: Task<Void, Never>?
    private var optionsSink: AnyCancellable?
    private var sourceItems: [FileItem] = []
    private var sourceContentResults: [ContentFileItem] = []
    private var cachedItems: [FileItem] = []
    private var pageCursor = ResultPageCursor()
    private var loadedCount: Int { pageCursor.count }
    private var searchGeneration: UInt64 = 0
    private let sessionId: UInt64
    private var allowQuickFilterAutoResetForCurrentSearch = false

    private static let pageSize: Int = 100

    static var cacheDir: String {
        let base = NSSearchPathForDirectoriesInDomains(
            .applicationSupportDirectory, .userDomainMask, true
        ).first ?? NSTemporaryDirectory()
        let appCache = (base as NSString).appendingPathComponent("com.maceverything.app/local")
        try? FileManager.default.createDirectory(
            atPath: appCache, withIntermediateDirectories: true
        )
        return appCache
    }

    static var cachePath: String {
        return (cacheDir as NSString).appendingPathComponent("index.bin")
    }

    static var walPath: String {
        return (cacheDir as NSString).appendingPathComponent("index.wal")
    }

    static var pagesPath: String {
        return (cacheDir as NSString).appendingPathComponent("index.pages")
    }

    static var ptablePath: String {
        return (cacheDir as NSString).appendingPathComponent("index.ptable")
    }

    static var v6Path: String {
        return (cacheDir as NSString).appendingPathComponent("index.v6")
    }

    static var contentIndexPath: String {
        return (cacheDir as NSString).appendingPathComponent("content_index.bin")
    }

    static var contentWalPath: String {
        return (cacheDir as NSString).appendingPathComponent("content_index.wal")
    }

    init(service: SearchServiceModel? = nil, bridge: MacSearchBridge = .shared()) {
        self.service = service ?? .shared
        self.bridge = bridge
        self.sessionId = Self.nextSessionId()
        optionsSink = searchOptions.objectWillChange.sink { [weak self] _ in
            Task { @MainActor [weak self] in
                self?.onSearchOptionsChanged()
            }
        }
    }

    private var maxResults: UInt32 {
        UInt32(settings.maxResults)
    }

    private func onSearchOptionsChanged() {
        guard service.scanComplete, !awaitingSubmission, !SearchInput.normalized(searchText).isEmpty, !isContentSearch else { return }
        cancelPendingSearch()
        resetResults()
        updateHighlightHints()
        performSearch(searchText)
    }

    private func updateHighlightHints() {
        let query = SearchInput.contentKeyword(searchText).map(SearchInput.quoted) ?? composedQuery(for: searchText)
        guard !query.isEmpty else { highlightHints = []; return }
        highlightHints = bridge.parseHighlightHints(query).map { HighlightHint(from: $0) }
    }

    private nonisolated static let sessionCounter = OSAllocatedUnfairLock(initialState: UInt64(0))

    private nonisolated static func nextSessionId() -> UInt64 {
        sessionCounter.withLock { value in
            value &+= 1
            return value
        }
    }

    private func resetResults() {
        renameRequestedItemID = nil
        sourceItems = []
        cachedItems = []
        displayItems = []
        contentResults = []
        sourceContentResults = []
        pageCursor.reset(total: 0)
        resultCount = 0
        resultLimitReached = false
        queryTimeMs = 0
        clearSelection()
    }

    private func onSearchTextChanged() {
        cancelPendingSearch()
        settledTask?.cancel()
        awaitingSubmission = false
        resetResults()
        updateHighlightHints()
        let text = SearchInput.normalized(searchText)
        allowQuickFilterAutoResetForCurrentSearch = true

        if text.isEmpty {
            showingRecent = false
            isContentSearch = false
            contentKeyword = ""
            ghostSuggestion = nil
            if service.scanComplete {
                if settings.startupDisplayMode == .recent {
                    // Slight delay so the stale query's dispatch_apply threads
                    // detect the generation change and exit before we compete for the thread pool
                    recentTask = Task { @MainActor [weak self] in
                        try? await Task.sleep(nanoseconds: 20_000_000) // 20ms
                        guard !Task.isCancelled, let self else { return }
                        self.loadRecentFiles()
                    }
                }
            }
            return
        }
        showingRecent = false

        let content = SearchInput.contentKeyword(text)
        isContentSearch = content != nil
        contentKeyword = content ?? ""
        guard settings.searchAsYouType else {
            awaitingSubmission = true
            updateGhostSuggestion()
            return
        }
        if let content, content.isEmpty { return }
        isSearching = true
        searchTask = Task { @MainActor [weak self] in
            // Keep the longer delay for content I/O. Filename changes can
            // share one short debounce while remaining independently cancellable.
            try? await Task.sleep(nanoseconds: content == nil ? 40_000_000 : 300_000_000)
            guard !Task.isCancelled, let self else { return }
            self.searchTask = nil
            if let content { self.performContentSearch(content) }
            else { self.performSearch(text) }
        }

        updateGhostSuggestion()
        scheduleHistoryRecord()
    }

    private func performSearch(_ keyword: String) {
        awaitingSubmission = false
        isSearching = true
        let bridge = self.bridge
        let maxResults = self.maxResults
        let pageSize = Self.pageSize
        let gen = searchGeneration
        let sessionId = self.sessionId
        let databaseID = selectedDatabaseID
        let query = composedQuery(for: keyword)
        applyUICommands(from: query)
        activeQueryTask?.cancel()
        activeQueryTask = Task.detached { [weak self] in
            guard !Task.isCancelled else { return }
            let start = DispatchTime.now().uptimeNanoseconds
            // P-4: Use batch method — single engine lock, no NSNumber boxing
            let results = bridge.queryResults(query, maxResults: maxResults, sessionId: sessionId, databaseID: databaseID)
            guard !Task.isCancelled else { return }
            let elapsed = Double(DispatchTime.now().uptimeNanoseconds - start) / 1_000_000
            var items: [FileItem] = []
            items.reserveCapacity(results.count)
            for r in results {
                guard !Task.isCancelled else { return }
                items.append(fileItem(from: r))
            }
            let finalItems = items

            await MainActor.run { [weak self] in
                guard let self, self.searchGeneration == gen, !Task.isCancelled,
                      self.selectedDatabaseID == databaseID else { return }
                self.activeQueryTask = nil
                if finalItems.isEmpty,
                   self.quickFilter != .all,
                   self.settings.autoResetQuickFilterOnEmptyResults,
                   self.allowQuickFilterAutoResetForCurrentSearch {
                    self.allowQuickFilterAutoResetForCurrentSearch = false
                    self.isSearching = false
                    self.quickFilter = .all
                    return
                }
                self.allowQuickFilterAutoResetForCurrentSearch = false
                self.sourceItems = finalItems
                self.resultLimitReached = finalItems.count >= Int(maxResults)
                self.queryTimeMs = elapsed
                self.applySortedResults(pageSize: max(pageSize, self.loadedCount))
            }
        }
    }

    private func performContentSearch(_ keyword: String) {
        awaitingSubmission = false
        guard contentSearchAvailableForSelection, settings.contentIndexingEnabled, !keyword.isEmpty else {
            isSearching = false
            clearContentResults()
            contentKeyword = keyword
            return
        }
        let bridge = self.bridge
        let gen = searchGeneration
        isSearching = true
        let databaseID = selectedDatabaseID
        let snapshot = settings.snapshot
        let contentLimit = min(self.maxResults, 200)
        let sessionId = self.sessionId
        let stdRoots = snapshot.contentSearchRoots.map { URL(fileURLWithPath: $0).standardizedFileURL.path }
        let stdExcluded = snapshot.contentSearchExcludedPaths.map { URL(fileURLWithPath: $0).standardizedFileURL.path }
        activeQueryTask?.cancel()
        activeQueryTask = Task.detached { [weak self] in
            guard !Task.isCancelled else { return }
            let start = DispatchTime.now().uptimeNanoseconds
            let results = bridge.queryContent(keyword, maxResults: contentLimit, roots: stdRoots, excludedPaths: stdExcluded + ["/Volumes"], sessionId: sessionId)
            let elapsed = Double(DispatchTime.now().uptimeNanoseconds - start) / 1_000_000

            var items: [ContentFileItem] = []
            items.reserveCapacity(results.count)
            for r in results {
                guard !Task.isCancelled else { return }
                // Content indices are currently local-only. Old aggregate
                // snapshots can still contain removable-volume paths.
                guard r.filePath != "/Volumes", !r.filePath.hasPrefix("/Volumes/") else { continue }
                guard isAllowedContentSearchPath(
                    r.filePath,
                    standardizedRoots: stdRoots,
                    standardizedExcluded: stdExcluded
                ) else { continue }
                items.append(ContentFileItem(
                    id: "\(r.filePath):\(r.matchOffset)",
                    fileName: r.fileName,
                    filePath: r.filePath,
                    snippet: r.snippet,
                    matchOffset: r.matchOffset,
                    fileType: r.fileType
                ))
            }
            let finalItems = items

            await MainActor.run { [weak self] in
                guard let self, self.searchGeneration == gen, !Task.isCancelled,
                      self.selectedDatabaseID == databaseID else { return }
                self.activeQueryTask = nil
                self.isSearching = false
                self.sourceContentResults = finalItems
                self.applyContentFilter()
                self.resultLimitReached = results.count >= Int(contentLimit)
                self.queryTimeMs = elapsed
                self.drainRefresh()
            }
        }
    }

    func loadMore() {
        guard !isLoadingMore, loadedCount < cachedItems.count else { return }
        isLoadingMore = true
        // Already on MainActor: no deferred task may capture an obsolete cursor.
        let range = pageCursor.next(total: cachedItems.count, pageSize: Self.pageSize)
        displayItems.append(contentsOf: cachedItems[range])
        isLoadingMore = false
    }

    func cancelPendingSearch() {
        searchTask?.cancel()
        recentTask?.cancel()
        activeQueryTask?.cancel()
        presentationTask?.cancel()
        presentationTask = nil
        searchTask = nil
        refreshPending = false
        if refreshingVisibleResults { refreshingVisibleResults = false }
        searchGeneration &+= 1
        if activeQueryTask != nil {
            bridge.cancelSession(sessionId)
            activeQueryTask = nil
        }
        isSearching = false
        isLoadingMore = false
    }

    func onHistoryCleared() {
        settledTask?.cancel()
        ghostSuggestion = nil
    }

    deinit {
        searchTask?.cancel()
        recentTask?.cancel()
        activeQueryTask?.cancel()
        presentationTask?.cancel()
        settledTask?.cancel()
        bridge.cancelSession(sessionId)
    }

    func clearContentResults() {
        cancelPendingSearch()
        contentResults = []
        sourceContentResults = []
        resultCount = 0
        resultLimitReached = false
        queryTimeMs = 0
        if isContentSearch {
            contentKeyword = ""
        }
    }

    private func loadRecentFiles() {
        recentTask?.cancel()
        isSearching = true
        let bridge = self.bridge
        let gen = searchGeneration
        let databaseID = selectedDatabaseID
        let limit = UInt32(settings.recentItemsLimit)
        let quickFilter = self.quickFilter
        recentTask = Task.detached { [weak self] in
            // P-4: Use batch method — single engine lock, no NSNumber boxing
            let results = bridge.recentResults(limit, databaseID: databaseID)
            var items: [FileItem] = []
            items.reserveCapacity(results.count)
            for r in results {
                guard !Task.isCancelled else { return }
                items.append(fileItem(from: r))
            }
            let finalItems = Self.filteredByQuickFilter(items, quickFilter: quickFilter)
            await MainActor.run { [weak self] in
                guard let self, self.searchGeneration == gen, !Task.isCancelled else { return }
                guard self.selectedDatabaseID == databaseID else { return }
                self.recentTask = nil
                self.showingRecent = true
                self.sourceItems = finalItems
                self.applySortedResults(pageSize: max(Self.pageSize, self.loadedCount))
                self.resultLimitReached = false
                self.queryTimeMs = 0
            }
        }
    }

    func sortBy(_ field: SortField) {
        if settings.sortField == field {
            settings.sortAscending.toggle()
        } else {
            settings.sortField = field
            settings.sortAscending = field == .modified || field == .size ? false : true
        }
        refreshPresentation()
    }

    func select(_ item: FileItem) {
        selectedItemIDs = [item.id]
        selectedItemID = item.id
        selectionAnchorID = item.id
    }

    func select(_ item: FileItem, extending: Bool, toggling: Bool) {
        if extending, let anchorID = selectionAnchorID,
           let anchorIndex = displayItems.firstIndex(where: { $0.id == anchorID }),
           let targetIndex = displayItems.firstIndex(where: { $0.id == item.id }) {
            let range = min(anchorIndex, targetIndex)...max(anchorIndex, targetIndex)
            selectedItemIDs = Set(displayItems[range].map(\.id))
            selectedItemID = item.id
            return
        }

        if toggling {
            if selectedItemIDs.contains(item.id) {
                selectedItemIDs.remove(item.id)
                selectedItemID = selectedItemIDs.first
            } else {
                selectedItemIDs.insert(item.id)
                selectedItemID = item.id
                selectionAnchorID = selectionAnchorID ?? item.id
            }
            return
        }

        select(item)
    }

    func prepareContextMenu(for item: FileItem) {
        if !selectedItemIDs.contains(item.id) {
            select(item)
        } else {
            selectedItemID = item.id
        }
    }

    func selectedItemsInDisplayOrder() -> [FileItem] {
        let ids = selectedItemIDs
        guard !ids.isEmpty else { return [] }
        return displayItems.filter { ids.contains($0.id) }
    }

    func clearSelection() {
        selectedItemID = nil
        selectedItemIDs = []
        selectionAnchorID = nil
    }

    func selectContent(_ item: ContentFileItem) {
        selectedItemID = item.id
        selectedItemIDs = [item.id]
        selectionAnchorID = item.id
    }

    var selectedContentItem: ContentFileItem? {
        contentResults.first { $0.id == selectedItemID }
    }

    func selectNext() -> Bool {
        if isContentSearch {
            guard !contentResults.isEmpty else { return false }
            let next = contentResults.firstIndex { $0.id == selectedItemID }.map { min($0 + 1, contentResults.count - 1) } ?? 0
            selectContent(contentResults[next])
            return true
        }
        guard !displayItems.isEmpty else { return false }
        if let currentID = selectedItemID,
           let idx = displayItems.firstIndex(where: { $0.id == currentID }) {
            if idx == displayItems.count - 1 && hasMoreResults { loadMore() }
            let nextIdx = min(idx + 1, displayItems.count - 1)
            select(displayItems[nextIdx])
        } else {
            if let first = displayItems.first { select(first) }
        }
        return true
    }

    func selectPrevious() -> Bool {
        if isContentSearch {
            guard !contentResults.isEmpty else { return false }
            let index = contentResults.firstIndex { $0.id == selectedItemID } ?? contentResults.count
            guard index > 0 else { return false }
            selectContent(contentResults[index - 1])
            return true
        }
        guard !displayItems.isEmpty else { return false }
        if let currentID = selectedItemID,
           let idx = displayItems.firstIndex(where: { $0.id == currentID }) {
            if idx == 0 { return false }
            select(displayItems[idx - 1])
        } else {
            if let last = displayItems.last { select(last) }
        }
        return true
    }

    func openSelectedOrFirst() {
        guard !isSearching, !awaitingSubmission else { return }
        if isContentSearch {
            if let item = selectedContentItem ?? contentResults.first {
                FileActions.open(URL(fileURLWithPath: item.filePath))
            }
            return
        }
        if let selectedItemID,
           let selected = displayItems.first(where: { $0.id == selectedItemID }) {
            openFile(selected)
        } else if let first = displayItems.first {
            openFile(first)
        }
    }

    func activateSelectedOrFirstResult() -> Bool {
        guard !isSearching, !awaitingSubmission else { return false }
        if isContentSearch {
            guard let first = contentResults.first else { return false }
            if selectedContentItem != nil { openSelectedOrFirst() }
            else { selectContent(first) }
            return true
        }
        guard let first = displayItems.first else { return false }
        if let selectedItemID,
           let selected = displayItems.first(where: { $0.id == selectedItemID }) {
            openFile(selected)
        } else {
            select(first)
        }
        return true
    }

    func requestRenameForSelected() {
        guard !isSearching, !awaitingSubmission else { return }
        guard let id = selectedItemID,
              let item = displayItems.first(where: { $0.id == id }),
              IndexedFileAccess.validate([item]) else { return }
        renameRequestedItemID = id
    }

    func deleteSelectedFile() {
        guard !isSearching, !awaitingSubmission else { return }
        if isContentSearch {
            guard let item = selectedContentItem else { return }
            let removed = FileActions.trash([URL(fileURLWithPath: item.filePath)])
            if removed.contains(item.filePath) { removeContentItem(id: item.id) }
            return
        }
        let items = selectedItemsInDisplayOrder()
        guard !items.isEmpty, IndexedFileAccess.validate(items) else { return }
        let removed = FileActions.trash(items.map { URL(fileURLWithPath: $0.fullPath) })
        for item in items where removed.contains(item.fullPath) { removeItemFromResults(id: item.id) }
    }

    func deleteItem(_ item: FileItem) {
        guard !isSearching, !awaitingSubmission else { return }
        guard IndexedFileAccess.validate([item]) else { return }
        if FileActions.trash([URL(fileURLWithPath: item.fullPath)]).contains(item.fullPath) {
            removeItemFromResults(id: item.id)
        }
    }

    func removeContentItem(id: String) {
        guard let removed = contentResults.first(where: { $0.id == id }) else { return }
        // A file can have more than one snippet. Trashing it removes every hit.
        sourceContentResults.removeAll { $0.filePath == removed.filePath }
        applyContentFilter()
        clearSelection()
    }

    func removeItemFromResults(id: String) {
        defer {
            if presentationTask != nil { applySortedResults(pageSize: max(loadedCount, Self.pageSize)) }
        }
        let visibleCount = displayItems.count
        displayItems.removeAll { $0.id == id }
        cachedItems.removeAll { $0.id == id }
        sourceItems.removeAll { $0.id == id }
        pageCursor.reset(total: cachedItems.count, visible: displayItems.count)
        // Refill the visible prefix. Otherwise deleting the whole page would
        // show the empty-state branch and hide the remaining pages forever.
        let refill = pageCursor.next(total: cachedItems.count, pageSize: visibleCount - displayItems.count)
        displayItems.append(contentsOf: cachedItems[refill])
        resultCount = cachedItems.count
        if selectedItemID == id {
            selectedItemID = nil
        }
        selectedItemIDs.remove(id)
        if selectionAnchorID == id {
            selectionAnchorID = selectedItemID
        }
    }

    func updateItemName(oldID: String, newName: String) {
        defer {
            if presentationTask != nil { applySortedResults(pageSize: max(loadedCount, Self.pageSize)) }
        }
        var newID: String?
        let updateIn = { (items: inout [FileItem]) in
            if let idx = items.firstIndex(where: { $0.id == oldID }) {
                let old = items[idx]
                let computedID = old.databaseID + ":" + (old.path as NSString).appendingPathComponent(newName)
                newID = computedID
                items[idx] = FileItem(id: computedID, index: old.index, name: newName,
                                      path: old.path, type: old.type,
                                      size: old.size, modTime: old.modTime,
                                      databaseID: old.databaseID, databaseName: old.databaseName, online: old.online)
            }
        }
        updateIn(&displayItems)
        updateIn(&cachedItems)
        updateIn(&sourceItems)
        if selectedItemID == oldID {
            selectedItemID = newID
        }
        if selectedItemIDs.remove(oldID) != nil, let newID {
            selectedItemIDs.insert(newID)
        }
        if selectionAnchorID == oldID {
            selectionAnchorID = newID
        }
    }

    func copySelectedFile() {
        guard !isSearching, !awaitingSubmission else { return }
        if isContentSearch {
            guard let item = selectedContentItem else { return }
            NSPasteboard.general.clearContents()
            NSPasteboard.general.writeObjects([NSURL(fileURLWithPath: item.filePath)])
            return
        }
        let items = selectedItemsInDisplayOrder()
        guard !items.isEmpty, IndexedFileAccess.validate(items) else { return }
        NSPasteboard.general.clearContents()
        NSPasteboard.general.writeObjects(items.map { NSURL(fileURLWithPath: $0.fullPath) })
    }

    func selectedFileURLs() -> [URL] {
        guard !isSearching, !awaitingSubmission else { return [] }
        if isContentSearch {
            return selectedContentItem.map { [URL(fileURLWithPath: $0.filePath)] } ?? []
        }
        let items = selectedItemsInDisplayOrder()
        guard IndexedFileAccess.validate(items, showAlert: false) else { return [] }
        return items.map { URL(fileURLWithPath: $0.fullPath) }
    }

    private var presentation: FilePresentation {
        FilePresentation(field: settings.sortField, ascending: settings.sortAscending,
                         path: SearchInput.normalized(pathFilter), find: SearchInput.normalized(findbarFilter))
    }

    private func refreshPresentation() {
        // Sorting or filtering changes which rows are valid for display.
        if refreshingVisibleResults { refreshingVisibleResults = false }
        // An in-flight query will read the latest display options on arrival.
        guard !isContentSearch, !isSearching || presentationTask != nil else { return }
        applySortedResults(pageSize: max(loadedCount, Self.pageSize))
    }

    private func applySortedResults(pageSize: Int) {
        presentationTask?.cancel()
        presentationTask = nil
        let options = presentation
        guard !sourceItems.isEmpty, options.requiresWork else {
            commitResults(sourceItems, pageSize: pageSize)
            return
        }
        let input = sourceItems
        let generation = searchGeneration
        let database = selectedDatabaseID
        isSearching = true
        presentationTask = Task.detached(priority: .userInitiated) { [weak self] in
            guard let output = try? options.apply(to: input), !Task.isCancelled else { return }
            await MainActor.run { [weak self] in
                guard let self, !Task.isCancelled, self.searchGeneration == generation,
                      self.selectedDatabaseID == database else { return }
                if self.presentation != options {
                    self.applySortedResults(pageSize: max(pageSize, self.loadedCount))
                    return
                }
                self.commitResults(output, pageSize: max(pageSize, self.loadedCount))
            }
        }
    }

    private func commitResults(_ items: [FileItem], pageSize: Int) {
        presentationTask = nil
        cachedItems = items
        pageCursor.reset(total: cachedItems.count, visible: pageSize)
        resultCount = cachedItems.count
        displayItems = Array(cachedItems.prefix(loadedCount))
        if !selectedItemIDs.isEmpty {
            selectedItemIDs.formIntersection(displayItems.lazy.map(\.id))
        }
        if let selectedItemID, !selectedItemIDs.contains(selectedItemID) {
            self.selectedItemID = selectedItemIDs.first
        }
        if let selectionAnchorID, !selectedItemIDs.contains(selectionAnchorID) {
            self.selectionAnchorID = selectedItemID
        }
        isSearching = false
        drainRefresh()
    }

    private static let fileTypeApplication: UInt8 = 5

    private func openFile(_ item: FileItem) {
        guard IndexedFileAccess.validate([item]) else { return }
        FileActions.open(URL(fileURLWithPath: item.fullPath), application: item.type == Self.fileTypeApplication)
    }

    func onWindowFocusChanged(_ focused: Bool) {
        if !focused {
            // Record search text to history when window loses focus
            let text = searchText
            if text.count >= 2 && !text.lowercased().hasPrefix("infile:") {
                historyStore.recordQuery(text)
            }
        }
        service.onWindowFocusChanged(focused)
    }

    func refreshForServiceUpdate() {
        guard service.scanComplete, !awaitingSubmission else { return }
        if !selectedDatabaseID.isEmpty,
           !service.indexDatabases.contains(where: { $0.identifier == selectedDatabaseID }) {
            selectedDatabaseID = ""
            onDatabaseSelectionChanged()
            return
        }
        if searchTask != nil { return }
        if isSearching {
            refreshPending = true
            return
        }
        let empty = SearchInput.normalized(searchText).isEmpty
        if empty && settings.startupDisplayMode != .recent { return }
        if isContentSearch && contentKeyword.isEmpty { return }
        cancelPendingSearch()
        refreshingVisibleResults = isContentSearch ? !contentResults.isEmpty : !displayItems.isEmpty
        if isContentSearch {
            performContentSearch(contentKeyword)
        } else if empty {
            loadRecentFiles()
        } else {
            performSearch(searchText)
        }
    }

    private func drainRefresh() {
        if refreshingVisibleResults { refreshingVisibleResults = false }
        guard refreshPending else { return }
        refreshPending = false
        refreshForServiceUpdate()
    }

    func onQuickFilterChanged() {
        guard service.scanComplete else { return }
        if !isContentSearch {
            allowQuickFilterAutoResetForCurrentSearch = false
            rerunCurrentSearch()
        }
    }

    var contentSearchAvailableForSelection: Bool {
        selectedDatabaseID.isEmpty || selectedDatabaseID == "local"
    }

    func onDatabaseSelectionChanged() {
        if service.scanComplete && !awaitingSubmission && !isContentSearch {
            allowQuickFilterAutoResetForCurrentSearch = false
            rerunCurrentSearch()
            return
        }
        cancelPendingSearch()
        resetResults()
        if service.scanComplete && !awaitingSubmission && isContentSearch {
            performContentSearch(contentKeyword)
        }
    }

    func onPathFilterChanged() {
        guard service.scanComplete, !isContentSearch else { return }
        refreshPresentation()
    }

    var hasMoreResults: Bool {
        loadedCount < cachedItems.count
    }

    // H-9: Cached to avoid recomputing lowercased() + hasPrefix on every access
    private(set) var contentKeyword: String = ""

    // MARK: - Ghost text autocomplete

    private static let systemKeywords: [String] = [
        // Basic filters (most common first)
        "ext:", "size:", "file:", "folder:", "path:", "nopath:", "parent:", "depth:", "len:",
        // Date filters
        "dm:", "dc:", "da:", "datemodified:", "datecreated:", "dateaccessed:",
        // Modifiers
        "case:", "nocase:", "regex:", "ww:", "wfn:", "wholeword:", "wholefilename:",
        // Macros
        "audio:", "video:", "pic:", "doc:", "exe:", "zip:",
        // Other
        "content:", "type:",
        // UI commands
        "sort:", "columns:",
    ]

    private static func systemKeywordMatch(for text: String) -> String? {
        let lower = text.lowercased()
        // Only match single partial words: no spaces, no colon already present
        guard !lower.isEmpty, !lower.contains(" "), !lower.contains(":") else { return nil }

        let matches = systemKeywords.filter { $0.hasPrefix(lower) }
        // Prefer shorter keywords, then alphabetical
        return matches.min { a, b in
            if a.count != b.count { return a.count < b.count }
            return a < b
        }
    }

    private func updateGhostSuggestion() {
        let text = searchText
        guard !text.isEmpty, !text.lowercased().hasPrefix("infile:") else {
            ghostSuggestion = nil
            return
        }
        // Priority 1: search history match
        if let match = historyStore.bestMatch(for: text),
           match.lowercased() != text.lowercased() {
            ghostSuggestion = text + match.dropFirst(text.count)
            return
        }
        // Priority 2: system keyword match
        if let keyword = Self.systemKeywordMatch(for: text) {
            ghostSuggestion = text + keyword.dropFirst(text.count)
            return
        }
        ghostSuggestion = nil
    }

    private func scheduleHistoryRecord() {
        settledTask?.cancel()
        let text = SearchInput.normalized(searchText)
        guard text.count >= 2, SearchInput.contentKeyword(text) == nil else { return }
        settledTask = Task { @MainActor [weak self] in
            try? await Task.sleep(nanoseconds: 2_000_000_000) // 2 seconds
            guard !Task.isCancelled, let self, SearchInput.normalized(self.searchText) == text else { return }
            self.historyStore.recordQuery(text)
        }
    }

    func acceptGhostSuggestion() {
        guard let suggestion = ghostSuggestion else { return }
        searchText = suggestion
        ghostSuggestion = nil
        historyStore.recordQuery(suggestion)
        if !settings.searchAsYouType {
            if !suggestion.isEmpty {
                submitSearch()
            }
        }
    }

    func submitSearch() {
        guard !SearchInput.normalized(searchText).isEmpty else { return }
        if settings.searchAsYouType && !isSearching {
            if settings.enterKeyAction == .rename && selectedItemID != nil {
                requestRenameForSelected()
                return
            }
            if activateSelectedOrFirstResult() {
                return
            }
        }
        cancelPendingSearch()
        allowQuickFilterAutoResetForCurrentSearch = true
        showingRecent = false
        if let keyword = SearchInput.contentKeyword(searchText) {
            contentKeyword = keyword
            isContentSearch = true
            performContentSearch(keyword)
        } else {
            isContentSearch = false
            performSearch(searchText)
        }
        scheduleHistoryRecord()
    }

    private func composedQuery(for keyword: String) -> String {
        var query = searchOptions.buildQuery(keyword)
        if let token = quickFilter.queryToken {
            query = query.trimmingCharacters(in: .whitespacesAndNewlines)
            query = SearchInput.applyingFilter(token, to: query)
        }
        return query
    }

    /// Extract UI commands (sort:, columns:) from the query and apply to settings.
    private func applyUICommands(from query: String) {
        guard query.utf8.contains(UInt8(ascii: ":")) else { return }
        let commands = bridge.extractUICommands(fromQuery: query)
        guard !commands.isEmpty else { return }

        if let sortArg = commands["sort"] {
            let lower = sortArg.lowercased()
            // Direction keywords
            if lower == "ascending" || lower == "asc" {
                if !settings.sortAscending { settings.sortAscending = true }
            } else if lower == "descending" || lower == "desc" {
                if settings.sortAscending { settings.sortAscending = false }
            }
            // Field keywords
            else if let field = sortFieldFromString(lower) {
                if settings.sortField != field {
                    settings.sortField = field
                    // Default direction: name/ext/path ascending, size/modified descending
                    switch field {
                    case .size, .modified:
                        settings.sortAscending = false
                    default:
                        settings.sortAscending = true
                    }
                }
            }
        }

        if let colArg = commands["columns"] {
            applyColumnsCommand(colArg)
        }
    }

    private func sortFieldFromString(_ s: String) -> SortField? {
        switch s {
        case "name":                    return .name
        case "size":                    return .size
        case "modified", "dm", "date":  return .modified
        case "ext", "extension":        return .ext
        case "path":                    return .path
        case "relevance", "default":    return .relevance
        default:                        return nil
        }
    }

    private func applyColumnsCommand(_ arg: String) {
        let cols = Set(arg.lowercased().split(separator: ";").map(String.init))
        let wantSize = cols.contains("size")
        let wantDm = cols.contains("dm") || cols.contains("modified")
        let wantExt = cols.contains("ext") || cols.contains("extension")
        let wantPath = cols.contains("path")
        if settings.showSize != wantSize { settings.showSize = wantSize }
        if settings.showModifiedDate != wantDm { settings.showModifiedDate = wantDm }
        if settings.showExtension != wantExt { settings.showExtension = wantExt }
        if settings.showPath != wantPath { settings.showPath = wantPath }
    }

    private func applyContentFilter() {
        let needle = SearchInput.normalized(findbarFilter)
        contentResults = needle.isEmpty ? sourceContentResults : sourceContentResults.filter {
            $0.fileName.localizedCaseInsensitiveContains(needle) || $0.snippet.localizedCaseInsensitiveContains(needle)
        }
        resultCount = contentResults.count
        if let selectedItemID, !contentResults.contains(where: { $0.id == selectedItemID }) { clearSelection() }
    }

    func onFindbarFilterChanged() {
        guard service.scanComplete else { return }
        if isContentSearch { applyContentFilter(); return }
        refreshPresentation()
    }

    func toggleFindbar() {
        showFindbar.toggle()
        if !showFindbar {
            findbarFilter = ""
            onFindbarFilterChanged()
        }
    }

    private nonisolated static func filteredByQuickFilter(_ items: [FileItem], quickFilter: QuickFilter) -> [FileItem] {
        switch quickFilter {
        case .all:
            return items
        case .files:
            return items.filter { $0.type == 1 || $0.type == 5 }
        case .folders:
            return items.filter { $0.type == 2 }
        case .apps:
            return items.filter { $0.fileExtension == "app" }
        case .documents:
            let exts: Set<String> = ["pdf", "doc", "docx", "xls", "xlsx", "ppt", "pptx", "txt", "md", "rtf", "pages", "numbers", "key"]
            return items.filter { exts.contains($0.fileExtension) }
        case .images:
            let exts: Set<String> = ["jpg", "jpeg", "png", "gif", "bmp", "tiff", "webp", "svg", "heic", "heif"]
            return items.filter { exts.contains($0.fileExtension) }
        case .code:
            let exts: Set<String> = ["swift", "h", "m", "mm", "cpp", "c", "hpp", "rs", "go", "py", "js", "ts", "tsx", "jsx", "java", "kt", "rb", "php", "sh", "zsh", "json", "xml", "yml", "yaml", "toml", "sql", "css", "scss", "html"]
            return items.filter { exts.contains($0.fileExtension) }
        case .archives:
            let exts: Set<String> = ["zip", "rar", "7z", "tar", "gz", "bz2", "xz", "tgz", "zst", "lz4"]
            return items.filter { exts.contains($0.fileExtension) }
        }
    }

    func onRecentDisplaySettingsChanged() {
        guard SearchInput.normalized(searchText).isEmpty, service.scanComplete else { return }
        rerunCurrentSearch()
    }

    private func rerunCurrentSearch() {
        guard !awaitingSubmission else { return }
        cancelPendingSearch()
        resetResults()
        updateHighlightHints()
        if SearchInput.normalized(searchText).isEmpty {
            if settings.startupDisplayMode == .recent {
                loadRecentFiles()
            } else {
                showingRecent = false
            }
        } else {
            performSearch(searchText)
        }
    }
}
