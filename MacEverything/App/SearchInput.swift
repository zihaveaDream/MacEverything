import Foundation

enum SearchInput {
    static func quoted(_ text: String) -> String {
        "\"" + text.replacingOccurrences(of: "\\", with: "\\\\")
            .replacingOccurrences(of: "\"", with: "\\\"") + "\""
    }

    static func applyingFilter(_ filter: String, to query: String) -> String {
        let query = normalized(query)
        guard !query.isEmpty else { return filter }
        return "<\(composableQuery(query))> \(filter)"
    }

    static func applyingMatchOptions(to query: String, regex: Bool = false, caseSensitive: Bool = false,
                                     wholeWord: Bool = false, wholeFilename: Bool = false) -> String {
        guard !query.isEmpty else { return query }
        var result = regex ? "regex:" + quoted(query) : composableQuery(query)
        if !regex {
            if wholeWord { result = "ww:<\(result)>" }
            else if wholeFilename { result = "wfn:<\(result)>" }
        }
        if caseSensitive { result = "case:<\(result)>" }
        return result
    }

    private static func regexArgumentStart(in query: String, at index: String.Index) -> String.Index? {
        let tail = query[index...].prefix(13).lowercased()
        for prefix in ["nocase:regex:", "case:regex:", "regex:"] where tail.hasPrefix(prefix) {
            return query.index(index, offsetBy: prefix.count)
        }
        return nil
    }

    private static func composableQuery(_ query: String) -> String {
        // Raw regex: consumes the rest of a query. Quote its argument before
        // surrounding the query with a group so the added filter stays outside.
        var index = query.startIndex, inQuote = false
        while index < query.endIndex {
            let ch = query[index]
            if ch == "\\" && inQuote {
                index = query.index(after: index)
                if index < query.endIndex { index = query.index(after: index) }
                continue
            }
            if ch == "\"" { inQuote.toggle() }
            let boundary = index == query.startIndex || query[query.index(before: index)].isWhitespace
                || "<|!".contains(query[query.index(before: index)])
            if !inQuote && boundary, let start = regexArgumentStart(in: query, at: index) {
                if start == query.endIndex || query[start] != "\"" {
                    return query[..<start] + quoted(String(query[start...]))
                }
            }
            index = query.index(after: index)
        }
        return query
    }

    static func normalized(_ text: String) -> String {
        text.trimmingCharacters(in: .whitespacesAndNewlines)
    }

    static func absolutePaths(_ paths: [String]) -> [String] {
        var seen = Set<String>()
        return paths.compactMap { raw in
            guard !normalized(raw).isEmpty else { return nil }
            let expanded = (raw as NSString).expandingTildeInPath
            guard expanded.hasPrefix("/") else { return nil }
            let path = URL(fileURLWithPath: expanded).standardizedFileURL.path
            return seen.insert(path).inserted ? path : nil
        }
    }

    static func contentKeyword(_ text: String) -> String? {
        let text = normalized(text)
        guard text.lowercased().hasPrefix("infile:") else { return nil }
        return normalized(String(text.dropFirst(7)))
    }

    static func contains(path: String, in root: String) -> Bool {
        let path = URL(fileURLWithPath: path).standardizedFileURL.path
        let root = URL(fileURLWithPath: root).standardizedFileURL.path
        return path == root || (root == "/" ? path.hasPrefix("/") : path.hasPrefix(root + "/"))
    }

    /// Expand whole macro tokens once, leaving quoted strings and paths intact.
    static func expandMacros(_ query: String, macros: [String: String]) -> String {
        let macros = Dictionary(macros.sorted { $0.key < $1.key }.map { key, value in
            (key.hasSuffix(":") ? key : key + ":", value)
        }, uniquingKeysWith: { first, _ in first })
        guard !macros.isEmpty else { return query }
        var output = "", index = query.startIndex, quoted = false
        while index < query.endIndex {
            let character = query[index]
            if character == "\\" && quoted {
                output.append(character)
                index = query.index(after: index)
                if index < query.endIndex {
                    output.append(query[index])
                    index = query.index(after: index)
                }
                continue
            }
            if character == "\"" { quoted.toggle() }
            let boundary = index == query.startIndex || query[query.index(before: index)].isWhitespace
                || "<|!".contains(query[query.index(before: index)])
            if !quoted && boundary, let argument = regexArgumentStart(in: query, at: index) {
                if argument < query.endIndex && query[argument] == "\"" {
                    output += query[index..<argument]
                    index = argument
                    continue
                } else {
                    output += query[index...]
                    break
                }
            }
            if !quoted && boundary,
               let colon = query[index...].firstIndex(where: { $0 == ":" || $0.isWhitespace || "<>|!\"".contains($0) }),
               query[colon] == ":" {
                let end = query.index(after: colon)
                let token = String(query[index..<end])
                if let expansion = macros[token] {
                    output += expansion
                    if end < query.endIndex && !query[end].isWhitespace && query[end] != ">" && query[end] != "|" {
                        output += " "
                    }
                    index = end
                    continue
                }
            }
            output.append(character)
            index = query.index(after: index)
        }
        return output
    }
}

/// A cursor describes the visible prefix; reconcile it after every deletion.
struct ResultPageCursor {
    private(set) var count = 0

    mutating func reset(total: Int, visible: Int = 0) {
        count = min(max(0, total), max(0, visible))
    }

    mutating func next(total: Int, pageSize: Int) -> Range<Int> {
        let total = max(0, total)
        let start = min(count, total)
        count = start + min(max(0, pageSize), total - start)
        return start..<count
    }
}
