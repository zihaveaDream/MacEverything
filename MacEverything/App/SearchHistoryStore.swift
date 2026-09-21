import Foundation

/// Injectable settings/storage; persisted revisions keep windows and Clear in sync.
@MainActor
final class SearchHistoryStore {
    static let defaultsKey = "searchHistory"
    static let didClear = Notification.Name("MacEverything.searchHistoryDidClear")

    struct Entry: Codable {
        var query: String
        var lastUsed: Date
        var count: Int
    }

    private let defaults: UserDefaults
    private let configuration: () -> (enabled: Bool, limit: Int)
    private var entries: [Entry] = []
    private var storedData: Data?

    init(defaults: UserDefaults = .standard, configuration: @escaping () -> (enabled: Bool, limit: Int)) {
        self.defaults = defaults
        self.configuration = configuration
    }

    func recordQuery(_ query: String) {
        let settings = configuration()
        guard settings.enabled, settings.limit > 0 else { return }
        let query = SearchInput.normalized(query)
        guard query.count >= 2, query.utf8.count <= 4096, SearchInput.contentKeyword(query) == nil else { return }
        synchronize()
        let lower = query.lowercased()
        if let index = entries.firstIndex(where: { $0.query.lowercased() == lower }) {
            entries[index].query = query
            entries[index].lastUsed = Date()
            if entries[index].count < Int.max { entries[index].count += 1 }
        } else {
            entries.append(Entry(query: query, lastUsed: Date(), count: 1))
        }
        entries.sort { $0.lastUsed > $1.lastUsed }
        entries = Array(entries.prefix(min(settings.limit, 5000)))
        guard let data = try? JSONEncoder().encode(entries) else { return }
        storedData = data
        defaults.set(data, forKey: Self.defaultsKey)
    }

    func recentEntries(limit: Int = 20) -> [Entry] {
        let settings = configuration()
        guard settings.enabled, settings.limit > 0, limit > 0 else { return [] }
        synchronize()
        return Array(entries.prefix(min(limit, settings.limit, 5000)))
    }

    func bestMatch(for prefix: String) -> String? {
        guard !prefix.isEmpty else { return nil }
        let prefix = prefix.lowercased()
        return recentEntries(limit: 5000).filter { $0.query.lowercased().hasPrefix(prefix) }
            .max { lhs, rhs in
                lhs.count == rhs.count ? lhs.lastUsed < rhs.lastUsed : lhs.count < rhs.count
            }?.query
    }

    private func synchronize() {
        let data = defaults.data(forKey: Self.defaultsKey)
        guard data != storedData else { return }
        storedData = data
        guard let data, data.count <= 32 * 1024 * 1024,
              let decoded = try? JSONDecoder().decode([Entry].self, from: data) else {
            entries = []
            return
        }
        var seen = Set<String>()
        entries = decoded.sorted { $0.lastUsed > $1.lastUsed }.filter {
            $0.query.count >= 2 && $0.query.utf8.count <= 4096 && $0.count > 0
                && SearchInput.contentKeyword($0.query) == nil
                && seen.insert($0.query.lowercased()).inserted
        }
        entries = Array(entries.prefix(5000))
    }
}
