#pragma once
#include "SearchEngine.h"
#include <algorithm>
#include <memory>
#include <queue>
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

// A compacted or reloaded engine can reuse an ID for an unrelated path.
// Capture identities around query(), then check them again under the lock
// that reads the selected rows. New records can be appended concurrently.
struct DatabaseQueryReader {
    const IndexDatabaseSource& source;
    uint64_t epoch;
    uint64_t compaction;
    std::vector<uint32_t> ids;
    std::vector<int64_t> times;
    std::vector<size_t> destinations;

    explicit DatabaseQueryReader(const IndexDatabaseSource& db) : source(db) {
        std::shared_lock lock(db.engine->mutex_);
        epoch = db.engine->phase2Epoch_;
        compaction = db.engine->compactionGeneration();
    }

    bool validUnlocked() const {
        return epoch == source.engine->phase2Epoch_ &&
               compaction == source.engine->compactionGeneration();
    }

    bool readTimes() {
        const auto& engine = *source.engine;
        times.reserve(ids.size());
        std::shared_lock lock(engine.mutex_);
        if (!validUnlocked()) return false;
        size_t kept = 0;
        for (auto id : ids) {
            if (id >= engine.types_.size()) return false;
            if (!engine.types_[id]) continue;
            ids[kept++] = id;
            times.push_back(engine.modTimes_[id]);
        }
        ids.resize(kept);
        return true;
    }

    bool materialize(std::vector<DatabaseFileResult>& output, const QueryCancelCtx& cancel) const {
        const auto& engine = *source.engine;
        for (size_t first = 0; first < destinations.size();) {
            if (cancel.cancelled()) return false;
            const auto end = std::min(first + 256, destinations.size());
            {
                std::shared_lock lock(engine.mutex_);
                if (!validUnlocked()) return false;
                for (size_t i = first; i < end; ++i) {
                    auto& row = output[destinations[i]];
                    row.record = engine.recordUnlocked(ids[i]);
                    if (!row.record.type) return false;
                }
            }
            for (; first < end; ++first) {
                auto& row = output[destinations[first]];
                row.databaseID = source.id;
                row.databaseName = source.name;
                row.online = source.online;
            }
        }
        return true;
    }

    // Both merge policies consume a prefix from each source. Keep every
    // source's original query limit: its tie ordering can depend on that limit.
    static void plan(std::vector<DatabaseQueryReader>& readers, size_t count, bool recent) {
        size_t next = 0;
        if (readers.size() == 1) {
            auto& slots = readers.front().destinations;
            slots.reserve(count);
            while (next < count) slots.push_back(next++);
        } else if (!recent) {
            for (size_t i = 0; next < count; ++i) {
                for (auto& reader : readers) {
                    if (i < reader.ids.size()) reader.destinations.push_back(next++);
                    if (next == count) break;
                }
            }
        } else {
            // Per-engine recents are already sorted. Stable merge breaks ties
            // by source position, retaining the original ID order within it.
            auto older = [&](size_t lhs, size_t rhs) {
                auto& a = readers[lhs];
                auto& b = readers[rhs];
                const auto x = a.times[a.destinations.size()];
                const auto y = b.times[b.destinations.size()];
                return x == y ? lhs > rhs : x < y;
            };
            std::priority_queue<size_t, std::vector<size_t>, decltype(older)> queue(older);
            for (size_t i = 0; i < readers.size(); ++i)
                if (!readers[i].ids.empty()) queue.push(i);
            while (next < count) {
                auto index = queue.top();
                queue.pop();
                auto& reader = readers[index];
                reader.destinations.push_back(next++);
                if (reader.destinations.size() < reader.ids.size()) queue.push(index);
            }
        }
    }

    static bool merge(std::vector<DatabaseQueryReader>& readers, size_t count, bool recent,
                      const QueryCancelCtx& cancel, std::vector<DatabaseFileResult>& output) {
        plan(readers, count, recent);
        output.resize(count);
        bool complete = true;
        for (const auto& reader : readers) {
            if (!reader.materialize(output, cancel)) { complete = false; break; }
        }
        if (complete) return !cancel.cancelled();

        // A deletion between planning and copying can leave holes. Capture
        // surviving rows in their original order, then re-plan over owned
        // records. Another deletion cannot invalidate those copies. A remap
        // still requires a new query before any old IDs may be dereferenced.
        if (cancel.cancelled()) return false;
        output.clear();
        std::vector<std::vector<FileRecord>> live(readers.size());
        size_t total = 0;
        for (size_t i = 0; i < readers.size(); ++i) {
            auto& reader = readers[i];
            const auto& engine = *reader.source.engine;
            auto& rows = live[i];
            rows.reserve(reader.ids.size());
            reader.destinations.clear();
            reader.times.clear();
            for (size_t first = 0; first < reader.ids.size();) {
                if (cancel.cancelled()) return false;
                const auto end = std::min(first + 256, reader.ids.size());
                std::shared_lock lock(engine.mutex_);
                if (!reader.validUnlocked()) return false;
                for (; first < end; ++first) {
                    const auto id = reader.ids[first];
                    if (id >= engine.types_.size()) return false;
                    if (!engine.types_[id]) continue;
                    reader.ids[rows.size()] = id;
                    rows.push_back(engine.recordUnlocked(id));
                    if (recent) reader.times.push_back(rows.back().modTime);
                }
            }
            reader.ids.resize(rows.size());
            total += rows.size();
        }
        count = std::min(count, total);
        plan(readers, count, recent);
        output.resize(count);
        for (size_t i = 0; i < readers.size(); ++i) {
            const auto& reader = readers[i];
            const auto& db = reader.source;
            for (size_t j = 0; j < reader.destinations.size(); ++j) {
                if ((j & 255) == 0 && cancel.cancelled()) return false;
                output[reader.destinations[j]] = {std::move(live[i][j]), db.id, db.name, db.online};
            }
        }
        return !cancel.cancelled();
    }

    static std::vector<DatabaseFileResult> run(
        const std::vector<IndexDatabaseSource>& sources, const std::string& keyword,
        uint32_t limit, uint64_t sessionID, bool recent, bool useTrigram,
        QueryTimingInfo* singleTiming = nullptr) {
        auto generation = databaseQueryGeneration(sessionID);
        const QueryCancelCtx cancel{generation.get(), generation->fetch_add(1, std::memory_order_relaxed) + 1};
        // A concurrent compaction or reload may invalidate the ID space.
        // Retry with fresh IDs, bounding work during sustained churn.
        for (unsigned attempt = 0; attempt < 3; ++attempt) {
            std::vector<DatabaseQueryReader> readers;
            readers.reserve(sources.size());
            size_t total = 0;
            bool retry = false;
            for (const auto& source : sources) {
                if (!source.engine) continue;
                if (cancel.cancelled()) return {};
                auto& reader = readers.emplace_back(source);
                if (recent) {
                    reader.ids = source.engine->recentIndices(limit);
                    if (sources.size() > 1 && !reader.readTimes()) { retry = true; break; }
                } else {
                    QueryTimingInfo unused;
                    reader.ids = source.engine->query(keyword, limit, useTrigram,
                                                      singleTiming ? *singleTiming : unused, sessionID);
                }
                total += reader.ids.size();
            }
            if (retry) continue;
            if (cancel.cancelled()) return {};
            const size_t count = limit ? std::min<size_t>(total, limit) : total;
            std::vector<DatabaseFileResult> output;
            if (merge(readers, count, recent, cancel, output)) return output;
            if (cancel.cancelled()) return {};
        }
        return {};
    }
};

inline std::vector<DatabaseFileResult> queryIndexDatabases(
    const std::vector<IndexDatabaseSource>& sources, const std::string& keyword,
    uint32_t limit, uint64_t sessionID = 0, bool recent = false, bool useTrigram = true) {
    return DatabaseQueryReader::run(sources, keyword, limit, sessionID, recent, useTrigram);
}
