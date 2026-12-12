import AppKit
import Foundation
import SwiftUI
@testable import MacEverything

@MainActor
private final class TabSelection: ObservableObject {
    @Published var firstSelected = true
}

private struct SearchContentsHarness: View {
    let first: SearchViewModel
    let second: SearchViewModel
    @ObservedObject var selection: TabSelection

    var body: some View {
        ZStack {
            ContentView(viewModel: first, isSelected: selection.firstSelected)
                .opacity(selection.firstSelected ? 1 : 0)
                .allowsHitTesting(selection.firstSelected)
            ContentView(viewModel: second, isSelected: !selection.firstSelected)
                .opacity(selection.firstSelected ? 0 : 1)
                .allowsHitTesting(!selection.firstSelected)
        }
    }
}

/// Exercise the real view model without scanning or changing the user's index.
private final class QueryBridge: MacSearchBridge, @unchecked Sendable {
    private let lock = NSLock()
    private var requests: [(String, UInt64)] = []
    // Deterministically hold each refresh until another notification has
    // arrived, independent of load or clock resolution on the test machine.
    let refreshPermit = DispatchSemaphore(value: 0)

    var queries: [String] {
        lock.lock()
        defer { lock.unlock() }
        return requests.map(\.0)
    }

    var sessions: Set<UInt64> {
        lock.lock()
        defer { lock.unlock() }
        return Set(requests.map(\.1))
    }

    private func record(_ query: String, session: UInt64) {
        lock.lock()
        requests.append((query, session))
        lock.unlock()
        // Deliberately finish an obsolete request after its replacement.
        if query == "slow" { Thread.sleep(forTimeInterval: 0.25) }
    }

    override func queryResults(_ keyword: String, maxResults: UInt32,
                               sessionId: UInt64, databaseID: String) -> [MEFileResult] {
        record(keyword, session: sessionId)
        var size: UInt64 = 1
        if keyword == "continuous" {
            size = UInt64(queries.filter { $0 == keyword }.count)
            guard refreshPermit.wait(timeout: .now() + 5) == .success else { return [] }
        }
        return [MEFileResult(name: keyword + ".txt", path: "/tmp/MacEverythingInteractionTests",
                             type: 1, size: size, modTime: 0)]
    }

    override func queryContent(_ keyword: String, maxResults: UInt32, roots: [String],
                               excludedPaths: [String], sessionId: UInt64) -> [MEContentResult] {
        record("infile:" + keyword, session: sessionId)
        return [MEContentResult(fileName: keyword + ".txt",
                                filePath: "/tmp/MacEverythingInteractionTests/" + keyword + ".txt",
                                snippet: keyword, matchOffset: 0, fileType: 1)]
    }

    override func recentResults(_ count: UInt32, databaseID: String) -> [MEFileResult] {
        [MEFileResult(name: "recent.txt", path: "/tmp/MacEverythingInteractionTests",
                      type: 1, size: 1, modTime: 0)]
    }

    override func cancelSession(_ sessionId: UInt64) {}
}

@main
private struct SearchInteractionTests {
    @MainActor private static var passed = 0

    @MainActor private static func check(_ condition: @autoclosure () -> Bool, _ message: String) {
        guard condition() else { fatalError(message) }
        passed += 1
    }

    @MainActor private static func waitFor(_ message: String, until condition: () -> Bool) async {
        let deadline = Date().addingTimeInterval(3)
        while !condition(), Date() < deadline {
            try? await Task.sleep(nanoseconds: 10_000_000)
        }
        check(condition(), message)
    }

    @MainActor static func main() async {
        let defaults = UserDefaults.standard
        let domain = Bundle.main.bundleIdentifier ?? ProcessInfo.processInfo.processName
        let originalDefaults = defaults.persistentDomain(forName: domain)
        defer {
            if let originalDefaults { defaults.setPersistentDomain(originalDefaults, forName: domain) }
            else { defaults.removePersistentDomain(forName: domain) }
        }

        let settings = AppSettings.shared
        settings.searchAsYouType = true
        settings.searchHistoryEnabled = false
        settings.startupDisplayMode = .empty
        settings.contentIndexingEnabled = true
        settings.contentSearchUsesIndexRoots = false
        settings.contentSearchUsesIndexExclusions = false
        settings.contentSearchRoots = ["/tmp/MacEverythingInteractionTests"]
        settings.contentSearchExcludedPaths = []
        let options = SearchOptions.shared
        options.isRegex = false
        options.isCaseSensitive = false
        options.isWholeWord = false
        options.isMatchFilename = false

        let service = SearchServiceModel(startImmediately: false)
        service.scanComplete = true
        let bridge = QueryBridge()
        let first = SearchViewModel(service: service, bridge: bridge)
        let second = SearchViewModel(service: service, bridge: bridge)
        let tab = TabItem(viewModel: first)
        let otherTab = TabItem(viewModel: second)
        let emptyTitle = tab.title

        first.searchText = "alpha"
        check(tab.title == "alpha", "typing updates the tab title immediately")
        await waitFor("initial query runs without a view callback") {
            first.displayItems.first?.name == "alpha.txt" && !first.isSearching
        }
        first.select(first.displayItems[0])

        first.searchText = "beta"
        check(first.displayItems.isEmpty && first.selectedItemID == nil,
              "editing invalidates old results and selection before Return can open them")
        check(tab.title == "beta", "replacing a query updates the same tab title")
        await waitFor("replacing A with B searches again in the same tab") {
            first.displayItems.first?.name == "beta.txt" && !first.isSearching
        }

        second.searchText = "other"
        await waitFor("another tab has its own search") { second.displayItems.first?.name == "other.txt" }
        first.searchText = "gamma"
        await waitFor("the original tab remains editable") { first.displayItems.first?.name == "gamma.txt" }
        check(second.searchText == "other" && otherTab.title == "other" && second.displayItems.first?.name == "other.txt",
              "editing a tab preserves the other tab's text, title and results")
        check(bridge.sessions.count == 2, "tabs use independent cancellation sessions")

        first.searchText = "one"
        first.searchText = "two"
        first.searchText = "final"
        await waitFor("rapid edits search the latest text") { first.displayItems.first?.name == "final.txt" }
        check(!bridge.queries.contains("one") && !bridge.queries.contains("two"), "debounce skips obsolete input")

        first.searchText = "slow"
        await waitFor("slow request started") { bridge.queries.contains("slow") }
        first.refreshForServiceUpdate()
        first.refreshForServiceUpdate()
        first.searchText = "latest"
        await waitFor("replacement finishes before the obsolete query") { first.displayItems.first?.name == "latest.txt" }
        try? await Task.sleep(nanoseconds: 300_000_000)
        check(first.displayItems.first?.name == "latest.txt", "late results cannot replace the current query")

        check(bridge.queries.filter { $0 == "slow" }.count == 1 &&
              bridge.queries.filter { $0 == "latest" }.count == 1,
              "index notifications during a slow request never replay obsolete text")

        settings.sortField = .size
        first.searchText = "continuous"
        await waitFor("continuous request started") { bridge.queries.contains("continuous") }
        check(first.showsSearchProgress, "initial search waits for the first correct page")
        for version in 1...3 {
            first.refreshForServiceUpdate()
            first.refreshForServiceUpdate()
            bridge.refreshPermit.signal()
            await waitFor("only one follow-up query runs per in-flight batch") {
                bridge.queries.filter { $0 == "continuous" }.count == version + 1
            }
            check(first.isSearching && !first.showsSearchProgress &&
                  first.displayItems.first?.size == UInt64(version),
                  "completed pages remain visible while later notifications are processed")
            check(!first.activateSelectedOrFirstResult() && first.selectedItemID == nil,
                  "Return cannot activate a page awaiting refresh")
        }
        bridge.refreshPermit.signal()
        await waitFor("the final page settles when notifications stop") {
            !first.isSearching && first.displayItems.first?.size == 4
        }
        first.select(first.displayItems[0])
        first.refreshForServiceUpdate()
        check(!first.showsSearchProgress && first.selectedItemID != nil, "same-query refresh keeps the selection")
        first.requestRenameForSelected()
        check(first.renameRequestedItemID == nil && first.selectedFileURLs().isEmpty,
              "pending refresh blocks rename and preview even while rows remain visible")
        first.quickFilter = .files
        first.onQuickFilterChanged()
        check(first.displayItems.isEmpty && first.selectedItemID == nil && first.showsSearchProgress,
              "changing the query options invalidates previous rows and selection")
        bridge.refreshPermit.signal()
        first.quickFilter = .all
        settings.sortField = .relevance

        first.searchText = "报告😀"
        check(tab.title == "报告😀", "Chinese and emoji are retained in tab titles")
        await waitFor("Unicode query runs") { first.displayItems.first?.name == "报告😀.txt" }
        first.searchText = String(repeating: "文😀", count: 15)
        check(tab.title == String(first.searchText.prefix(24)) + "...", "long tab titles truncate on character boundaries")

        first.searchText = " \n\t "
        check(tab.title == emptyTitle && first.displayItems.isEmpty && !first.isSearching,
              "clearing restores the empty title and removes stale results")
        first.searchText = "after-clear"
        await waitFor("search remains usable after clearing") { first.displayItems.first?.name == "after-clear.txt" }

        settings.searchAsYouType = false
        let requestCount = bridge.queries.count
        first.searchText = "manual-A"
        check(first.awaitingSubmission && first.displayItems.isEmpty && tab.title == "manual-A",
              "manual mode updates the title and waits for submission")
        try? await Task.sleep(nanoseconds: 120_000_000)
        check(bridge.queries.count == requestCount, "manual mode does not search before Return")
        first.submitSearch()
        await waitFor("manual A submits") { first.displayItems.first?.name == "manual-A.txt" }
        first.searchText = "manual-B"
        first.submitSearch()
        await waitFor("manual B replaces A in the same tab") { first.displayItems.first?.name == "manual-B.txt" }
        check(!first.awaitingSubmission, "manual submission clears the pending state")
        first.ghostSuggestion = "suggested"
        first.acceptGhostSuggestion()
        await waitFor("manual ghost suggestion submits once") { first.displayItems.first?.name == "suggested.txt" }
        check(bridge.queries.filter { $0 == "suggested" }.count == 1, "accepting a suggestion does not duplicate searches")

        settings.searchAsYouType = true
        first.searchText = "infile:content-A"
        await waitFor("switching to content search works") { first.contentResults.first?.snippet == "content-A" }
        first.searchText = "infile:content-B"
        check(first.contentResults.isEmpty, "editing content search removes stale snippets")
        await waitFor("content search can also be replaced in place") { first.contentResults.first?.snippet == "content-B" }
        first.searchText = "filename-again"
        await waitFor("switching back to filename search works") {
            !first.isContentSearch && first.contentResults.isEmpty && first.displayItems.first?.name == "filename-again.txt"
        }

        settings.startupDisplayMode = .recent
        first.searchText = ""
        await waitFor("clearing still loads recent files") { first.showingRecent && first.displayItems.first?.name == "recent.txt" }
        check(first.totalMatches == 0 && first.recentItemCount == 1, "recent items are not counted as search matches")
        first.searchText = "from-recent"
        await waitFor("a new query replaces recent files") {
            !first.showingRecent && first.displayItems.first?.name == "from-recent.txt"
        }
        first.cancelPendingSearch()
        second.cancelPendingSearch()

        _ = NSApplication.shared
        let window = NSWindow(contentRect: NSRect(x: 0, y: 0, width: 400, height: 100),
                              styleMask: [.titled], backing: .buffered, defer: false)
        let field = HighlightedNSTextView(frame: NSRect(x: 0, y: 0, width: 200, height: 40))
        field.focusRequested = true
        // The focus request precedes view/window attachment, as in a new tab.
        field.focusIfRequested()
        window.contentView?.addSubview(field)
        await waitFor("newly attached search fields receive their pending focus") { window.firstResponder === field }
        let hiddenField = HighlightedNSTextView(frame: NSRect(x: 0, y: 40, width: 200, height: 40))
        window.contentView?.addSubview(hiddenField)
        try? await Task.sleep(nanoseconds: 30_000_000)
        check(window.firstResponder === field, "a hidden tab with no focus request cannot steal focus")
        window.contentView = nil

        let selection = TabSelection()
        let contents = NSHostingView(rootView: SearchContentsHarness(first: first, second: second, selection: selection))
        window.setContentSize(NSSize(width: 800, height: 600))
        window.contentView = contents
        contents.layoutSubtreeIfNeeded()
        window.orderFront(nil)
        await waitFor("the selected tab focuses its real search field") {
            (window.firstResponder as? HighlightedNSTextView)?.string == "from-recent"
        }
        selection.firstSelected = false
        await waitFor("switching tabs transfers focus to the visible search field") {
            (window.firstResponder as? HighlightedNSTextView)?.string == "other"
        }
        let hiddenRequests = bridge.queries.filter { $0 == "from-recent" }.count
        let visibleRequests = bridge.queries.filter { $0 == "other" }.count
        NotificationCenter.default.post(name: .searchServiceDidRefresh, object: nil)
        await waitFor("index updates refresh the selected tab") {
            bridge.queries.filter { $0 == "other" }.count > visibleRequests && !second.isSearching
        }
        check(bridge.queries.filter { $0 == "from-recent" }.count == hiddenRequests,
              "hidden tabs defer index notifications")
        if let activeField = window.firstResponder as? HighlightedNSTextView {
            activeField.insertText("edited-through-field", replacementRange: NSRange(location: 0, length: (activeField.string as NSString).length))
        }
        await waitFor("editing the AppKit field triggers a new search through its binding") {
            second.displayItems.first?.name == "edited-through-field.txt"
        }
        check(first.searchText == "from-recent" && second.tabTitle == "edited-through-field",
              "the hidden tab stays unchanged while the active tab's title updates")
        selection.firstSelected = true
        await waitFor("switching back restores the original field and query") {
            (window.firstResponder as? HighlightedNSTextView)?.string == "from-recent"
        }
        await waitFor("a pending refresh runs only once on tab activation") {
            bridge.queries.filter { $0 == "from-recent" }.count == hiddenRequests + 1 && !first.isSearching
        }
        let otherInput = NSTextField(frame: NSRect(x: 10, y: 10, width: 180, height: 25))
        contents.addSubview(otherInput)
        check(window.makeFirstResponder(otherInput), "another input can receive focus")
        try? await Task.sleep(nanoseconds: 30_000_000)
        first.pathFilter = "/tmp"
        try? await Task.sleep(nanoseconds: 60_000_000)
        check(!(window.firstResponder is HighlightedNSTextView), "updating filters does not pull focus away from another input")
        window.orderOut(nil)
        window.contentView = nil
        first.cancelPendingSearch()
        second.cancelPendingSearch()

        print("Search interactions: \(passed) checks passed")
    }
}
