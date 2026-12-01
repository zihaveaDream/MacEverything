import Foundation

@main
struct SearchInputTests {
    @MainActor static func main() {
        var passed = 0
        func check(_ condition: @autoclosure () -> Bool, _ message: String) {
            guard condition() else { fatalError(message) }
            passed += 1
        }
        check(SearchInput.normalized(" \n\t ").isEmpty, "whitespace clears the search")
        check(SearchInput.contentKeyword("  INFILE: needle \n") == "needle", "normalized content query")
        check(SearchInput.contentKeyword("infile: ") == "", "empty content query retains its mode")
        check(SearchInput.absolutePaths(["", " ", "relative", "/a/../b", "/b"]) == ["/b"], "empty/relative index roots cannot expand into the working directory")
        check(SearchInput.contains(path: "/Users/a/report", in: "/"), "root scope includes descendants")
        check(!SearchInput.contains(path: "/Users/alice2/a", in: "/Users/alice"), "path component boundary")
        check(SearchInput.contains(path: "/Users/alice/folder/../a", in: "/Users/alice/"), "normalized paths")
        check(!SearchInput.contains(path: "/Users/alice/../private", in: "/Users/alice"), "outside path rejected")
        let macros = ["work": "ext:swift", "work2:": "work:"]
        check(SearchInput.expandMacros("work: report", macros: macros) == "ext:swift report", "macro expansion")
        check(SearchInput.expandMacros("/work: \"work:\" homework:", macros: macros) == "/work: \"work:\" homework:", "paths and quotes stay intact")
        check(SearchInput.expandMacros("work2:", macros: macros) == "work:", "no recursive expansion")
        check(SearchInput.expandMacros("work:report", macros: macros) == "ext:swift report", "macro suffix separation")
        check(SearchInput.expandMacros("\"quoted \\\" work:\"", macros: macros) == "\"quoted \\\" work:\"", "escaped quotes cannot expose a literal macro")
        check(SearchInput.expandMacros("regex:work:.*", macros: macros) == "regex:work:.*", "regex literals are not macros")
        check(SearchInput.applyingFilter("type:file", to: "foo | bar") == "<foo | bar> type:file", "filter scopes the entire OR expression")
        check(SearchInput.applyingFilter("type:file", to: "regex:a|b") == "<regex:\"a|b\"> type:file", "raw regex is quoted before adding a filter")
        check(SearchInput.applyingFilter("type:file", to: "regex:\"a|b\"") == "<regex:\"a|b\"> type:file", "quoted regex stays intact")
        check(SearchInput.applyingFilter("ext:txt", to: "case:regex:a|b") == "<case:regex:\"a|b\"> ext:txt", "case-sensitive raw regex composes with a filter")
        check(SearchInput.expandMacros("case:regex:a work:", macros: macros) == "case:regex:a work:", "chained raw regex cannot expose macros")
        check(SearchInput.expandMacros("case:regex:\"work:\" work:", macros: macros) == "case:regex:\"work:\" ext:swift", "macros after a quoted regex can still expand")
        check(SearchInput.applyingMatchOptions(to: "Alpha beta ext:txt", caseSensitive: true) == "case:<Alpha beta ext:txt>", "case option keeps metadata filters and covers every term")
        check(SearchInput.applyingMatchOptions(to: "Alpha | Beta ext:txt", caseSensitive: true, wholeWord: true) == "case:<ww:<Alpha | Beta ext:txt>>", "combined options preserve query structure")
        check(SearchInput.applyingMatchOptions(to: "a|b", regex: true, caseSensitive: true) == "case:<regex:\"a|b\">", "regex option quotes its literal expression")
        check(SearchInput.applyingMatchOptions(to: "\"My Report.txt\" ext:txt", wholeFilename: true) == "wfn:<\"My Report.txt\" ext:txt>", "whole filename supports quoted names and metadata filters")

        var page = ResultPageCursor()
        check(page.next(total: 101, pageSize: 100) == 0..<100, "first page")
        page.reset(total: 100, visible: 99)
        check(page.next(total: 100, pageSize: 100) == 99..<100, "deletion does not skip next result")
        page.reset(total: 1, visible: 0)
        check(page.next(total: 1, pageSize: 100) == 0..<1, "load after deleting entire page")
        page.reset(total: 200, visible: 100)
        check(page.next(total: 10, pageSize: 100) == 10..<10, "stale cursor remains safe")
        check(page.next(total: 0, pageSize: -1).isEmpty, "invalid bounds")
        page.reset(total: 200, visible: 0)
        check(page.next(total: 200, pageSize: 100) == 0..<100, "refill keeps remaining results visible after deleting a full page")
        page.reset(total: 1050, visible: 0)
        var recentRows: [Int] = []
        for _ in 0..<11 {
            recentRows.append(contentsOf: page.next(total: 1050, pageSize: 100))
        }
        check(recentRows == Array(0..<1050), "configured recent limit spans pages without missing or repeating rows")
        check(page.next(total: 1050, pageSize: 100).isEmpty, "configured recent list stops at its actual count")
        page.reset(total: 100, visible: 0)
        check(page.next(total: 100, pageSize: 100) == 0..<100, "reducing recent limit resets the previous pagination")

        let suite = "MacEverythingTests-\(UUID().uuidString)"
        let defaults = UserDefaults(suiteName: suite)!
        defer { defaults.removePersistentDomain(forName: suite) }
        var enabled = true, limit = 200
        let first = SearchHistoryStore(defaults: defaults) { (enabled, limit) }
        let second = SearchHistoryStore(defaults: defaults) { (enabled, limit) }
        first.recordQuery("alpha")
        second.recordQuery("beta")
        check(Set(first.recentEntries().map(\.query)) == ["alpha", "beta"], "windows merge history")
        defaults.removeObject(forKey: SearchHistoryStore.defaultsKey)
        check(first.bestMatch(for: "al") == nil, "clear invalidates suggestions")
        second.recordQuery("gamma")
        check(first.recentEntries().map(\.query) == ["gamma"], "clear cannot resurrect window cache")
        first.recordQuery("  infile: private text")
        check(first.recentEntries().count == 1, "content queries excluded")
        check(first.recentEntries(limit: -1).isEmpty, "negative limit safe")
        limit = 0
        check(first.bestMatch(for: "ga") == nil, "zero limit disables suggestions")
        limit = 200; enabled = false
        first.recordQuery("disabled")
        check(first.recentEntries().isEmpty, "disabled history hidden")
        enabled = true
        defaults.set(Data("broken JSON".utf8), forKey: SearchHistoryStore.defaultsKey)
        first.recordQuery("recovered")
        check(first.recentEntries().map(\.query) == ["recovered"], "corrupt history recovers")
        print("Search input/history/pagination: \(passed) checks passed")
    }
}
