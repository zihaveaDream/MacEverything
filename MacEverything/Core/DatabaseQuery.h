#pragma once
#include "SearchEngine.h"
#include <algorithm>
#include <memory>
#include <string>
#include <vector>

struct IndexDatabaseSource {
    std::string id, name, mountPath;
    bool online = true, syncing = false;
    std::shared_ptr<SearchEngine> engine;
};
struct DatabaseFileResult {
    FileRecord record;
    std::string databaseID, databaseName;
    bool online = true;
};

// A separate generation spans the whole federated query. SearchEngine advances
// its own generation on each query, so its token cannot serve as this barrier.
inline std::shared_ptr<std::atomic<uint64_t>> databaseQueryGeneration(uint64_t sessionID) {
    static std::mutex mutex;
    static std::unordered_map<uint64_t, std::weak_ptr<std::atomic<uint64_t>>> sessions;
    if (!sessionID) return std::make_shared<std::atomic<uint64_t>>(0);
    std::lock_guard<std::mutex> lock(mutex);
    if (sessions.size() > 256) {
        std::erase_if(sessions, [](const auto& entry) { return entry.second.expired(); });
    }
    auto& slot = sessions[sessionID];
    auto generation = slot.lock();
    if (!generation) { generation = std::make_shared<std::atomic<uint64_t>>(0); slot = generation; }
    return generation;
}
inline void cancelDatabaseQuery(uint64_t sessionID) {
    if (sessionID) databaseQueryGeneration(sessionID)->fetch_add(1, std::memory_order_relaxed);
}

// Each disk gets a chance to contribute even if the first disk alone fills the
// limit. Keep each engine's relevance ordering and bound work to limit per disk.
inline std::vector<DatabaseFileResult> queryIndexDatabases(
    const std::vector<IndexDatabaseSource>& sources, const std::string& keyword,
    uint32_t limit, uint64_t sessionID = 0, bool recent = false, bool useTrigram = true) {
    std::vector<std::vector<DatabaseFileResult>> matches;
    auto generation = databaseQueryGeneration(sessionID);
    const uint64_t expected = generation->fetch_add(1, std::memory_order_relaxed) + 1;
    auto cancelled = [&] { return generation->load(std::memory_order_relaxed) != expected; };
    size_t total = 0;
    for (const auto& source : sources) {
        if (!source.engine) continue;
        if (cancelled()) return {};
        auto indices = recent ? source.engine->recentIndices(limit) :
            source.engine->query(keyword, limit, useTrigram, sessionID);
        std::vector<DatabaseFileResult> rows;
        rows.reserve(indices.size());
        source.engine->forEachRecordWithPath(indices, [&](uint32_t, const FileRecord& record, const std::string&) {
            rows.push_back({record, source.id, source.name, source.online});
        });
        total += rows.size();
        matches.push_back(std::move(rows));
    }
    if (cancelled()) return {};
    std::vector<DatabaseFileResult> result;
    result.reserve(limit ? std::min<size_t>(limit, total) : total);
    if (recent) {
        for (auto& rows : matches) for (auto& row : rows) result.push_back(std::move(row));
        std::stable_sort(result.begin(), result.end(), [](const auto& a, const auto& b) {
            return a.record.modTime > b.record.modTime;
        });
        if (limit && result.size() > limit) result.resize(limit);
    } else {
        for (size_t i = 0; result.size() < total && (!limit || result.size() < limit); ++i) {
            for (auto& rows : matches) {
                if (i < rows.size()) result.push_back(std::move(rows[i]));
                if (limit && result.size() == limit) break;
            }
        }
    }
    return result;
}
