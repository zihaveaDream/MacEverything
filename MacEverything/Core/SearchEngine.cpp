#include "CollectorMetrics.h"
#include "SearchEngine.h"
#include "SubtreeRecords.h"
#include "StringUtils.h"
#include "IndexWAL.h"
#include "Logger.h"
#include <algorithm>
#include <thread>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>

std::string SearchEngine::makeFullPath(std::string_view path, std::string_view name) {
    if (path.empty() || path.back() == '/') {
        std::string result;
        result.reserve(path.size() + name.size());
        result.append(path);
        result.append(name);
        return result;
    }
    std::string result;
    result.reserve(path.size() + 1 + name.size());
    result.append(path);
    result += '/';
    result.append(name);
    return result;
}

uint32_t SearchEngine::internPath(const std::string& path) {
    auto it = pathLookup_.find(path);
    if (it != pathLookup_.end()) return it->second;
    uint32_t pIdx = pathPool_.append(path);
    pathLookup_[path] = pIdx;
    lowerPathLookup_[me::toLower(path)] = pIdx;
    return pIdx;
}

void SearchEngine::tombstoneAt(uint32_t idx) {
    types_[idx] = 0;
    markPageDirty(idx);
    sizes_[idx] = 0;
    modTimes_[idx] = 0;
    if (idx < birthTimes_.size()) birthTimes_[idx] = 0;
    if (idx < accessTimes_.size()) accessTimes_[idx] = 0;
    if (idx < inodes_.size()) inodes_[idx] = 0;
    if (idx < devIds_.size()) devIds_[idx] = 0;
    if (options_.enablePinyinInitials) pinyinInitialsPool_.tombstone(idx);
    namePool_.tombstone(idx);
    origNamePool_.tombstone(idx);
}

SearchEngine::MemoryBreakdown SearchEngine::memoryBreakdown() const {
    std::shared_lock lock(mutex_);
    MemoryBreakdown m;
    auto poolBytes = [](const StringPool& pool) {
        return pool.rawCapacity() + pool.entryCapacity() * sizeof(StringPool::Entry);
    };
    auto postingBytes = [](const auto& index) {
        size_t bytes = 0;
        for (const auto& [_, list] : index) {
            bytes += list.capacity() * sizeof(uint32_t);
        }
        return bytes;
    };
    auto stringMapBytes = [](const auto& map) {
        size_t bytes = map.bucket_count() * sizeof(void*);
        for (const auto& [key, _] : map) {
            bytes += sizeof(key) + key.capacity() + sizeof(uint32_t) + sizeof(void*);
        }
        return bytes;
    };
    auto pathHashMapBytes = [](const auto& map, const auto& collisions) {
        size_t bytes = map.bucket_count() * sizeof(void*);
        bytes += map.size() * (sizeof(uint64_t) + sizeof(uint32_t) + sizeof(void*));
        bytes += collisions.bucket_count() * sizeof(void*);
        for (const auto& [_, list] : collisions) {
            bytes += sizeof(uint64_t) + sizeof(list) + list.capacity() * sizeof(uint32_t) + sizeof(void*);
        }
        return bytes;
    };
    auto trigramMapBytes = [](const auto& map) {
        size_t bytes = map.bucket_count() * sizeof(void*);
        for (const auto& [_, list] : map) {
            bytes += sizeof(Trigram) + sizeof(list) + list.capacity() * sizeof(uint32_t) + sizeof(void*);
        }
        return bytes;
    };

    m.origNamePoolBytes = poolBytes(origNamePool_);
    m.namePoolBytes = poolBytes(namePool_);
    m.pinyinInitialsPoolBytes = poolBytes(pinyinInitialsPool_);
    m.pathPoolBytes = poolBytes(pathPool_);
    m.pathIndicesBytes = pathIndices_.capacity() * sizeof(uint32_t);
    m.typesBytes = types_.capacity() * sizeof(uint8_t);
    m.sizesBytes = sizes_.capacity() * sizeof(uint64_t);
    m.modTimesBytes = modTimes_.capacity() * sizeof(int64_t);
    m.birthTimesBytes = birthTimes_.capacity() * sizeof(int64_t);
    m.accessTimesBytes = accessTimes_.capacity() * sizeof(int64_t);
    m.inodesBytes = inodes_.capacity() * sizeof(uint64_t);
    m.devIdsBytes = devIds_.capacity() * sizeof(int32_t);
    m.pathIndexEntries = pathIndex_.size();
    for (const auto& [_, list] : pathIndexCollisions_) {
        m.pathIndexEntries += list.size();
    }
    m.pathIndexApproxBytes = pathHashMapBytes(pathIndex_, pathIndexCollisions_);
    m.pathLookupEntries = pathLookup_.size();
    m.pathLookupApproxBytes = stringMapBytes(pathLookup_);
    m.lowerPathLookupEntries = lowerPathLookup_.size();
    m.lowerPathLookupApproxBytes = stringMapBytes(lowerPathLookup_);
    m.nameTrigramEntries = nameTrigramIndex_.size();
    m.nameTrigramApproxBytes = trigramMapBytes(nameTrigramIndex_);
    m.nameTrigramPostingBytes = postingBytes(nameTrigramIndex_);
    m.pinyinTrigramEntries = pinyinInitialsTrigramIndex_.size();
    m.pinyinTrigramApproxBytes = trigramMapBytes(pinyinInitialsTrigramIndex_);
    m.pinyinTrigramPostingBytes = postingBytes(pinyinInitialsTrigramIndex_);
    m.pathTrigramEntries = pathTrigramIndex_.size();
    m.pathTrigramApproxBytes = trigramMapBytes(pathTrigramIndex_);
    m.pathTrigramPostingBytes = postingBytes(pathTrigramIndex_);
    m.pathIdxToRecordsBytes = pathIdxToRecords_.capacity() * sizeof(std::vector<uint32_t>);
    for (const auto& list : pathIdxToRecords_) {
        m.pathIdxToRecordsBytes += list.capacity() * sizeof(uint32_t);
    }
    m.pathIdxToRecordsBytes += directoryRuns_.capacity() * sizeof(std::vector<uint32_t>);
    for (const auto& run : directoryRuns_) m.pathIdxToRecordsBytes += run.capacity() * sizeof(uint32_t);
    m.extensionIndexEntries = extensionIndex_.size();
    m.extensionIndexApproxBytes = stringMapBytes(extensionIndex_);
    m.extensionIndexPostingBytes = postingBytes(extensionIndex_);
    m.cjkBigramEntries = cjkBigramIndex_.size();
    m.cjkBigramApproxBytes = cjkBigramIndex_.bucket_count() * sizeof(void*);
    for (const auto& [_, list] : cjkBigramIndex_) {
        m.cjkBigramApproxBytes += sizeof(uint32_t) + sizeof(list) + sizeof(void*);
    }
    m.cjkBigramPostingBytes = postingBytes(cjkBigramIndex_);

    m.totalApproxBytes =
        m.origNamePoolBytes + m.namePoolBytes + m.pinyinInitialsPoolBytes +
        m.pathPoolBytes + m.pathIndicesBytes +
        m.typesBytes + m.sizesBytes + m.modTimesBytes +
        m.birthTimesBytes + m.accessTimesBytes +
        m.inodesBytes +
        m.devIdsBytes + m.pathIndexApproxBytes + m.pathLookupApproxBytes +
        m.lowerPathLookupApproxBytes + m.nameTrigramApproxBytes +
        m.pinyinTrigramApproxBytes + m.pathTrigramApproxBytes +
        m.pathIdxToRecordsBytes + m.extensionIndexApproxBytes +
        m.cjkBigramApproxBytes;
    return m;
}

void SearchEngine::pushRecord(FileRecord&& rec) {
    types_.push_back(rec.type);
    sizes_.push_back(rec.size);
    modTimes_.push_back(static_cast<int64_t>(rec.modTime));
    birthTimes_.push_back(static_cast<int64_t>(rec.birthTime));
    accessTimes_.push_back(static_cast<int64_t>(rec.accessTime));
    inodes_.push_back(rec.inode);
    devIds_.push_back(rec.devId);
}

void SearchEngine::appendPinyinInitialsForRecordUnlocked(uint32_t idx, const std::string& name) {
    if (!options_.enablePinyinInitials) return;
    if (phase2Pending_.load(std::memory_order_acquire)) return;
    while (pinyinInitialsPool_.entryCount() < idx) {
        pinyinInitialsPool_.append("");
    }
    pinyinInitialsPool_.append(me::mandarinInitialsKey(name));
}

namespace {
uint64_t continuePathHash(uint64_t hash, std::string_view bytes) {
    for (unsigned char c : bytes) {
        hash ^= c;
        hash *= 1099511628211ULL;
    }
    return hash;
}
}

uint64_t SearchEngine::hashLowerFullPath(std::string_view lowerFullPath) {
    return continuePathHash(14695981039346656037ULL, lowerFullPath);
}

// Identity lookups and directory ordering must apply the same Unicode
// folding as indexForPath, including before secondary indices are ready.
std::string SearchEngine::directoryKey(const StringPool& paths, uint32_t parent) {
    return me::toLower(paths.str(parent));
}

uint32_t SearchEngine::rebuildPathIndexUnlocked() {
    pathIndex_.clear();
    pathIndexCollisions_.clear();
    if (!options_.enablePathIndex)
        return static_cast<uint32_t>(std::count_if(types_.begin(), types_.end(),
                                                   [](uint8_t type) { return type != 0; }));

    // FNV-1a can resume at the separator. Each interned directory is
    // folded and hashed once, with exactly the same join as makeFullPath.
    std::vector<uint64_t> prefixes(pathPool_.entryCount());
    for (uint32_t i = 0; i < prefixes.size(); ++i) {
        auto parent = directoryKey(pathPool_, i);
        if (!parent.empty() && parent.back() != '/') parent.push_back('/');
        prefixes[i] = hashLowerFullPath(parent);
    }
    pathIndex_.reserve(types_.size());
    uint32_t live = 0;
    for (uint32_t i = 0; i < types_.size(); ++i) {
        if (!types_[i]) continue;
        const auto hash = continuePathHash(prefixes[pathIndices_[i]], namePool_.view(i));
        auto [it, inserted] = pathIndex_.try_emplace(hash, i);
        if (inserted) {
            ++live;
            continue;
        }
        // Only a duplicate or a real hash collision needs a full string.
        const auto path = makeFullPath(directoryKey(pathPool_, pathIndices_[i]), namePool_.view(i));
        auto replace = [&](uint32_t& winner) {
            if (!lowerFullPathMatchesRecordUnlocked(winner, path)) return false;
            tombstoneAt(winner);
            winner = i;
            return true;
        };
        if (replace(it->second)) continue;
        auto& collisions = pathIndexCollisions_[hash];
        if (std::any_of(collisions.begin(), collisions.end(), replace)) continue;
        collisions.push_back(i);
        ++live;
    }
    return live;
}

bool SearchEngine::lowerFullPathMatchesRecordUnlocked(uint32_t idx,
                                                      const std::string& lowerFullPath) const {
    if (idx >= types_.size() || types_[idx] == 0) return false;
    std::string path = directoryKey(pathPool_, pathIndices_[idx]);
    auto name = namePool_.view(idx);
    std::string full = makeFullPath(path, name);
    return full == lowerFullPath;
}

uint32_t SearchEngine::findIndexForLowerPathUnlocked(const std::string& lowerFullPath) const {
    if (options_.enablePathIndex) {
        uint64_t hash = hashLowerFullPath(lowerFullPath);
        auto it = pathIndex_.find(hash);
        if (it != pathIndex_.end() &&
            lowerFullPathMatchesRecordUnlocked(it->second, lowerFullPath)) {
            return it->second;
        }
        auto collisionIt = pathIndexCollisions_.find(hash);
        if (collisionIt != pathIndexCollisions_.end()) {
            for (uint32_t idx : collisionIt->second) {
                if (lowerFullPathMatchesRecordUnlocked(idx, lowerFullPath)) return idx;
            }
        }
        // This index is complete even while secondary search indices are pending.
        // A miss means absence; scanning all records here makes each newly seen
        // path during WAL recovery/FSEvents O(database size).
        return UINT32_MAX;
    }
    for (uint32_t i = 0; i < types_.size(); i++) {
        if (types_[i] == 0) continue;
        std::string path = directoryKey(pathPool_, pathIndices_[i]);
        auto name = namePool_.view(i);
        std::string full = makeFullPath(path, name);
        if (full == lowerFullPath) return i;
    }
    return UINT32_MAX;
}

void SearchEngine::setPathIndexUnlocked(const std::string& lowerFullPath, uint32_t idx) {
    if (!options_.enablePathIndex) return;
    uint64_t hash = hashLowerFullPath(lowerFullPath);
    auto it = pathIndex_.find(hash);
    if (it == pathIndex_.end()) {
        pathIndex_[hash] = idx;
        return;
    }
    if (lowerFullPathMatchesRecordUnlocked(it->second, lowerFullPath)) {
        it->second = idx;
        return;
    }
    auto& collisions = pathIndexCollisions_[hash];
    for (uint32_t& existingIdx : collisions) {
        if (lowerFullPathMatchesRecordUnlocked(existingIdx, lowerFullPath)) {
            existingIdx = idx;
            return;
        }
    }
    collisions.push_back(idx);
}

void SearchEngine::erasePathIndexUnlocked(const std::string& lowerFullPath) {
    if (!options_.enablePathIndex) return;
    uint64_t hash = hashLowerFullPath(lowerFullPath);
    auto it = pathIndex_.find(hash);
    if (it != pathIndex_.end() &&
        lowerFullPathMatchesRecordUnlocked(it->second, lowerFullPath)) {
        pathIndex_.erase(it);
        auto collisionIt = pathIndexCollisions_.find(hash);
        if (collisionIt != pathIndexCollisions_.end() && !collisionIt->second.empty()) {
            pathIndex_[hash] = collisionIt->second.back();
            collisionIt->second.pop_back();
            if (collisionIt->second.empty()) pathIndexCollisions_.erase(collisionIt);
        }
        return;
    }
    auto collisionIt = pathIndexCollisions_.find(hash);
    if (collisionIt == pathIndexCollisions_.end()) return;
    auto& collisions = collisionIt->second;
    for (auto vit = collisions.begin(); vit != collisions.end(); ++vit) {
        if (lowerFullPathMatchesRecordUnlocked(*vit, lowerFullPath)) {
            collisions.erase(vit);
            if (collisions.empty()) pathIndexCollisions_.erase(collisionIt);
            return;
        }
    }
}

void SearchEngine::loadRecords(std::vector<FileRecord>&& records) {
    std::unique_lock lock(mutex_);

    const size_t n = records.size();

    // Build SoA columns from incoming records
    // The first live event should not copy every freshly built column.
    // Use the same bounded allowance as the v6 reader.
    const auto capacity = n + std::min<size_t>(n / 64, 2048);
    auto prepare = [&](auto& column) {
        column.reserve(capacity);
        column.resize(n);
    };
    prepare(types_);
    prepare(sizes_);
    prepare(modTimes_);
    prepare(birthTimes_);
    prepare(accessTimes_);
    prepare(inodes_);
    prepare(devIds_);
    for (size_t i = 0; i < n; i++) {
        types_[i] = records[i].type;
        sizes_[i] = records[i].size;
        modTimes_[i] = static_cast<int64_t>(records[i].modTime);
        birthTimes_[i] = static_cast<int64_t>(records[i].birthTime);
        accessTimes_[i] = static_cast<int64_t>(records[i].accessTime);
        inodes_[i] = records[i].inode;
        devIds_[i] = records[i].devId;
    }

    // Copy names into their final pool once. Bound temporary case-folded
    // strings to a block even for multi-million record full scans.
    size_t bytes = 0;
    for (const auto& record : records) bytes += record.name.size();
    origNamePool_.clear();
    namePool_.clear();
    const auto nameBytes = bytes + std::min<size_t>(bytes / 64, 128 * 1024);
    origNamePool_.reserve(nameBytes, capacity);
    namePool_.reserve(nameBytes, capacity);
    constexpr size_t blockSize = 32768;
    std::vector<std::string> lower(std::min(n, blockSize));
    for (size_t base = 0; base < n; base += blockSize) {
        const size_t count = std::min(blockSize, n - base);
        const size_t workers = std::clamp<size_t>(std::thread::hardware_concurrency(), 1, 8);
        const size_t stride = std::max<size_t>(2048, (count + workers - 1) / workers);
        auto fold = [&](size_t start) {
            for (size_t i = start; i < std::min(count, start + stride); ++i)
                lower[i] = me::toLower(records[base + i].name);
        };
        std::vector<std::thread> threads;
        for (size_t start = stride; start < count; start += stride)
            threads.emplace_back(fold, start);
        fold(0);
        for (size_t i = 0; i < count; ++i) origNamePool_.append(records[base + i].name);
        for (auto& thread : threads) thread.join();
        for (size_t i = 0; i < count; ++i) namePool_.append(lower[i]);
    }

    // Path deduplication: intern paths into pathPool_ + pathLookup_
    pathPool_.clear();
    pathLookup_.clear();
    lowerPathLookup_.clear();
    prepare(pathIndices_);
    for (size_t i = 0; i < n; i++) {
        pathIndices_[i] = internPath(records[i].path);
    }

    ++phase2Epoch_;
    const uint32_t actualLive = rebuildPathIndexUnlocked();

    installSecondaryIndices(buildSecondaryIndices(types_, namePool_, origNamePool_, pathPool_, true));
    rebuildPathIdxToRecords();
    phase2Pending_.store(false, std::memory_order_release);
    rebuildRecentCache();

    liveCount_.store(actualLive, std::memory_order_relaxed);

    // Initialize dirty page bitmap (no pages dirty after initial load)
    uint32_t pageCount = (static_cast<uint32_t>(n) + kRecordsPerPage - 1) / kRecordsPerPage;
    dirtyPages_.assign(pageCount, false);
    fullRewriteNeeded_.store(false, std::memory_order_relaxed);
}

void SearchEngine::loadRecordsV5(std::vector<FileRecord>&& records,
                                  std::vector<std::string>&& lowerNames,
                                  std::vector<uint32_t>&& pathIndices,
                                  StringPool&& pathDict,
                                  StringPool&& lowerPathDict) {
    std::unique_lock lock(mutex_);

    const size_t n = records.size();

    // Build SoA columns from incoming records
    types_.resize(n);
    sizes_.resize(n);
    modTimes_.resize(n);
    birthTimes_.resize(n);
    accessTimes_.resize(n);
    inodes_.resize(n);
    devIds_.resize(n);
    for (size_t i = 0; i < n; i++) {
        types_[i] = records[i].type;
        sizes_[i] = records[i].size;
        modTimes_[i] = static_cast<int64_t>(records[i].modTime);
        birthTimes_[i] = static_cast<int64_t>(records[i].birthTime);
        accessTimes_[i] = static_cast<int64_t>(records[i].accessTime);
        inodes_[i] = records[i].inode;
        devIds_[i] = records[i].devId;
    }

    // Build origNamePool_ from original-case names (for v6 persistence)
    {
        std::vector<std::string> origNames(n);
        for (size_t i = 0; i < n; i++) {
            origNames[i] = records[i].name;
        }
        origNamePool_.loadBulk(origNames);
    }

    // Install pre-lowered names directly into namePool_ (skip parallel toLower)
    namePool_.loadBulk(lowerNames);

    // Install pre-built path dictionaries (skip path dedup + internPath loop)
    pathPool_ = std::move(pathDict);
    (void)lowerPathDict; // lowerPathPool_ eliminated -- compute on-the-fly
    pathIndices_ = std::move(pathIndices);

    // Rebuild pathLookup_ and lowerPathLookup_ from pathPool_ entries
    pathLookup_.clear();
    lowerPathLookup_.clear();
    pathLookup_.reserve(pathPool_.entryCount());
    lowerPathLookup_.reserve(pathPool_.entryCount());
    for (uint32_t i = 0; i < pathPool_.entryCount(); i++) {
        if (pathPool_.isLive(i)) {
            pathLookup_[pathPool_.str(i)] = i;
            lowerPathLookup_[directoryKey(pathPool_, i)] = i;
        }
    }

    ++phase2Epoch_;
    const uint32_t actualLive = rebuildPathIndexUnlocked();

    installSecondaryIndices(buildSecondaryIndices(types_, namePool_, origNamePool_, pathPool_, true));
    rebuildPathIdxToRecords();
    phase2Pending_.store(false, std::memory_order_release);
    rebuildRecentCache();

    liveCount_.store(actualLive, std::memory_order_relaxed);

    // Initialize dirty page bitmap
    uint32_t pageCount = (static_cast<uint32_t>(n) + kRecordsPerPage - 1) / kRecordsPerPage;
    dirtyPages_.assign(pageCount, false);
    fullRewriteNeeded_.store(false, std::memory_order_relaxed);
}

FileRecord SearchEngine::getRecord(uint32_t index) const {
    std::shared_lock lock(mutex_);
    return recordUnlocked(index);
}

FileRecord SearchEngine::recordUnlocked(uint32_t index) const {
    if (index >= types_.size()) return {};
    FileRecord r;
    r.type = types_[index];
    if (r.type == 0) return r;
    r.name = origNamePool_.str(index);
    r.path = pathPool_.str(pathIndices_[index]);
    r.size = sizes_[index];
    r.modTime = static_cast<time_t>(modTimes_[index]);
    r.birthTime = index < birthTimes_.size() ? static_cast<time_t>(birthTimes_[index]) : 0;
    r.accessTime = index < accessTimes_.size() ? static_cast<time_t>(accessTimes_[index]) : 0;
    r.inode = inodes_[index];
    r.devId = devIds_[index];
    return r;
}

uint32_t SearchEngine::recordCount() const {
    std::shared_lock lock(mutex_);
    return static_cast<uint32_t>(types_.size());
}

uint32_t SearchEngine::addRecord(FileRecord&& record) {
    std::unique_lock lock(mutex_);

    uint32_t idx = static_cast<uint32_t>(types_.size());
    std::string fullPath = makeFullPath(record.path, record.name);
    std::string lowerFull = me::toLower(fullPath);
    std::string lower = me::toLower(record.name);

    if (wal_) wal_->append(WALOp::Add, fullPath, record);

    // Tombstone existing record at same path to prevent orphaned duplicates
    uint32_t oldIdx = findIndexForLowerPathUnlocked(lowerFull);
    if (oldIdx != UINT32_MAX) {
        time_t oldModTime = static_cast<time_t>(modTimes_[oldIdx]);
        removeTrigramsForRecord(oldIdx);
        removePinyinInitialsForRecord(oldIdx);
        removePathTrigramsForRecord(oldIdx);
        removeCJKBigramsForRecord(oldIdx, namePool_.data(oldIdx), namePool_.length(oldIdx));
        erasePathIndexUnlocked(lowerFull);
        tombstoneAt(oldIdx);
        liveCount_.fetch_sub(1, std::memory_order_relaxed);
        removeFromRecentCache(oldIdx, oldModTime);
    }

    // Intern path before moving record
    uint32_t pIdx = internPath(record.path);
    if (!phase2Pending_.load(std::memory_order_acquire) &&
        pIdx >= pathIdxToRecords_.size()) {
        ensurePathTrigramsForPathIdx(pIdx);
    }
    record.path.clear();
    record.path.shrink_to_fit();

    origNamePool_.append(record.name);
    appendPinyinInitialsForRecordUnlocked(idx, record.name);
    pushRecord(std::move(record));
    uint32_t nameIdx = namePool_.append(lower);
    (void)nameIdx; // nameIdx == idx since namePool_ grows in lockstep
    pathIndices_.push_back(pIdx);
    setPathIndexUnlocked(lowerFull, idx);

    addPathTrigramsForRecord(idx);
    if (!phase2Pending_.load(std::memory_order_acquire)) {
        addTrigramsForRecord(idx, namePool_.data(idx), namePool_.length(idx));
        addPinyinInitialsForRecord(idx);
        addExtensionForRecord(idx);
        addCJKBigramsForRecord(idx, namePool_.data(idx), namePool_.length(idx));
    }

    // Dirty page tracking
    if (idx / kRecordsPerPage >= dirtyPages_.size()) {
        dirtyPages_.resize(idx / kRecordsPerPage + 1, false);
    }
    markPageDirty(idx);

    liveCount_.fetch_add(1, std::memory_order_relaxed);
    addToRecentCache(idx, static_cast<time_t>(modTimes_[idx]));

    return idx;
}

bool SearchEngine::removeByPathUnlocked(const std::string& fullPath) {
    std::string lowerFull = me::toLower(fullPath);
    uint32_t idx = findIndexForLowerPathUnlocked(lowerFull);
    if (idx == UINT32_MAX) return false;

    if (wal_) wal_->append(WALOp::Remove, fullPath);

    time_t oldModTime = static_cast<time_t>(modTimes_[idx]);
    removeTrigramsForRecord(idx);
    removePinyinInitialsForRecord(idx);
    removePathTrigramsForRecord(idx);
    removeExtensionForRecord(idx);
    removeCJKBigramsForRecord(idx, namePool_.data(idx), namePool_.length(idx));
    erasePathIndexUnlocked(lowerFull);
    tombstoneAt(idx);

    liveCount_.fetch_sub(1, std::memory_order_relaxed);
    removeFromRecentCache(idx, oldModTime);

    return true;
}

bool SearchEngine::removeByPath(const std::string& fullPath) {
    std::unique_lock lock(mutex_);
    return removeByPathUnlocked(fullPath);
}

namespace {
std::string trimDirectory(std::string path) {
    while (path.size() > 1 && path.back() == '/') path.pop_back();
    return path;
}

bool atOrBelow(std::string_view path, std::string_view root) {
    return path.starts_with(root) &&
        (path.size() == root.size() || root == "/" || path[root.size()] == '/');
}
}

// Small subtrees use sorted physical IDs. A dense diff or a disabled/incomplete
// mapping uses a byte per parent and checks the SoA columns in physical order.
struct SearchEngine::SubtreeSelection {
    std::vector<uint32_t> ids;
    std::vector<uint8_t> parents;
    bool sequential = false;
    bool dense = false;

    bool contains(uint32_t pi) const { return pi < parents.size() && parents[pi]; }
};

SearchEngine::SubtreeSelection SearchEngine::selectSubtrees(
        const std::vector<std::string>& roots, bool exact) const {
    SubtreeSelection result;
    const uint32_t pathCount = pathPool_.entryCount();
    size_t indexedPaths = 0;
    for (const auto& run : directoryRuns_) indexedPaths += run.size();
    const bool fallback = !options_.enablePathTrigramIndex || indexedPaths != pathCount ||
        pathIdxToRecords_.size() != pathCount || mappedRecords_ != liveRecordCount();
#ifdef ME_COLLECTOR_METRICS
    ME_COUNT(fallbacks, fallback ? 1 : 0);
#endif
    std::vector<uint32_t> directories;
    size_t estimate = 0;
    for (const auto& input : roots) {
        if (input.empty() || input.front() != '/') continue;
        const auto root = trimDirectory(input);
        const auto key = me::toLower(root);
        if (fallback || root == "/") {
            result.sequential = true;
            result.parents.resize(pathCount);
            for (uint32_t pi = 0; pi < pathCount; ++pi) {
                if (exact ? atOrBelow(pathPool_.view(pi), root) : atOrBelow(directoryKey(pathPool_, pi), key))
                    result.parents[pi] = 1;
            }
            if (root == "/") break;
            continue;
        }
        // Exact parent and slash-prefixed descendants are two distinct ranges.
        // A sibling like "/dir-1" can sort between "/dir" and "/dir/child".
        const std::string descendants = key + "/";
        for (const auto& run : directoryRuns_) {
            auto collect = [&](const std::string& prefix, bool children) {
                auto it = std::lower_bound(run.begin(), run.end(), prefix,
                    [&](uint32_t pi, const std::string& value) { return directoryKey(pathPool_, pi) < value; });
                for (; it != run.end(); ++it) {
                    const auto folded = directoryKey(pathPool_, *it);
                    if (children ? !folded.starts_with(prefix) : folded != prefix) break;
                    if (exact && !atOrBelow(pathPool_.view(*it), root)) continue;
                    directories.push_back(*it);
                    estimate += pathIdxToRecords_[*it].size();
                }
            };
            collect(key, false);
            collect(descendants, true);
        }
    }
    auto scanColumns = [&] {
        result.sequential = true;
        result.parents.resize(pathCount);
        for (uint32_t pi : directories) result.parents[pi] = 1;
    };
    if (result.sequential || estimate > types_.size() / 4) {
        result.dense = estimate > types_.size() / 4;
        scanColumns();
    } else {
        result.ids.reserve(estimate);
        for (uint32_t pi : directories) {
            for (const auto id : pathIdxToRecords_[pi]) {
                if (id >= types_.size() || !types_[id] || pathIndices_[id] != pi) {
#ifdef ME_COLLECTOR_METRICS
                    ME_COUNT(fallbacks, 1);
#endif
                    scanColumns();
                    return result;
                }
                result.ids.push_back(id);
            }
        }
        if (directories.size() > 1) {
            std::sort(result.ids.begin(), result.ids.end());
            result.ids.erase(std::unique(result.ids.begin(), result.ids.end()), result.ids.end());
        }
    }
    return result;
}

std::pair<uint32_t, FileRecord> SubtreeRecords::lookup(const SearchEngine& engine, const std::string& path) {
    const auto lower = me::toLower(path);
    std::shared_lock lock(engine.mutex_);
    const auto id = engine.findIndexForLowerPathUnlocked(lower);
    return {id, engine.recordUnlocked(id)};
}

bool SubtreeRecords::visit(const SearchEngine& engine, const std::vector<std::string>& roots,
                           const Visitor& visitor) {
    std::shared_lock lock(engine.mutex_);
    const auto generation = engine.subtreeGeneration_;
    const auto selection = engine.selectSubtrees(roots, true);
    const size_t count = selection.sequential ? engine.types_.size() : selection.ids.size();
    constexpr size_t batchSize = 1024;
    std::vector<std::pair<uint32_t, FileRecord>> batch;
    batch.reserve(std::min(count, batchSize));
    for (size_t start = 0; start < count; start += batchSize) {
        const auto end = std::min(count, start + batchSize);
#ifdef ME_COLLECTOR_METRICS
        ME_COUNT(old_records, end - start);
#endif
        batch.clear();
        for (size_t i = start; i < end; ++i) {
            const auto id = selection.sequential ? static_cast<uint32_t>(i) : selection.ids[i];
            if (!engine.types_[id]) continue;
            if (selection.sequential && !selection.contains(engine.pathIndices_[id])) continue;
            batch.emplace_back(id, engine.recordUnlocked(id));
        }
        lock.unlock();
        for (const auto& [id, record] : batch) {
            if (!visitor(id, record)) return false;
        }
        lock.lock();
        if (generation != engine.subtreeGeneration_) return false;
    }
    return true;
}

uint32_t SubtreeRecords::removeExact(SearchEngine& engine, const std::string& path, bool* more) {
    return engine.removeSubtree(path, true, nullptr, more);
}

uint32_t SearchEngine::removeByPathPrefix(const std::string& pathPrefix) {
    return removeSubtree(pathPrefix, false);
}

uint32_t SearchEngine::batchRescanPrefix(const std::string& pathPrefix,
                                         std::vector<FileRecord>&& freshRecords) {
    return removeSubtree(pathPrefix, false, &freshRecords);
}

uint32_t SearchEngine::removeSubtree(const std::string& pathPrefix, bool exact,
                                     std::vector<FileRecord>* replacements, bool* more) {
    if (more) *more = false;
    const auto root = trimDirectory(pathPrefix);
    // Reject the entire operation, including insertion, for unsafe prefixes.
    if (root.size() <= 1 || root.front() != '/') {
        LOG_ERROR("SearchEngine", "Refused to remove an empty, relative or filesystem-root prefix");
        return 0;
    }
    const auto lowerPrefix = me::toLower(root);
    // Resolve candidates without blocking other readers. A concurrent update
    // invalidates every saved ID, so repeat under the exclusive lock if needed.
    auto prepare = [&] {
        auto scope = selectSubtrees({root}, exact);
        // Without a full-path index there may be several records for the
        // root itself. Inspect their original names as well as descendants.
        if (!options_.enablePathIndex) scope.sequential = true;
        if (!scope.sequential) {
            const auto rootId = findIndexForLowerPathUnlocked(lowerPrefix);
            if (rootId != UINT32_MAX)
                scope.ids.insert(std::lower_bound(scope.ids.begin(), scope.ids.end(), rootId), rootId);
        }
        return scope;
    };
    std::shared_lock read(mutex_);
    const auto generation = subtreeGeneration_;
    auto selection = prepare();
    read.unlock();
    std::unique_lock lock(mutex_);
    if (generation != subtreeGeneration_) selection = prepare();
    IndexWAL::Batch walBatch(wal_.get());

    uint32_t removed = 0;
    size_t logged = 0;
    auto removeIdx = [&](uint32_t idx, const std::string& lowerFullPath) {
        if (wal_) {
            std::string fullPath = makeFullPath(pathPool_.str(pathIndices_[idx]), origNamePool_.str(idx));
            wal_->append(WALOp::Remove, fullPath);
            logged += 1 + 2 * sizeof(uint32_t) + fullPath.size();
        }
        time_t oldModTime = static_cast<time_t>(modTimes_[idx]);
        if (!selection.dense) {
            removeTrigramsForRecord(idx);
            removePinyinInitialsForRecord(idx);
            removePathTrigramsForRecord(idx);
            removeExtensionForRecord(idx);
            removeCJKBigramsForRecord(idx, namePool_.data(idx), namePool_.length(idx));
        }
        erasePathIndexUnlocked(lowerFullPath);
        tombstoneAt(idx);
        liveCount_.fetch_sub(1, std::memory_order_relaxed);
        if (!replacements) removeFromRecentCache(idx, oldModTime);
        removed++;
    };

    const auto count = selection.sequential ? types_.size() : selection.ids.size();
#ifdef ME_COLLECTOR_METRICS
    ME_COUNT(old_records, count);
#endif
    const uint32_t rootId = selection.sequential && options_.enablePathIndex
        ? findIndexForLowerPathUnlocked(lowerPrefix) : UINT32_MAX;
    for (size_t i = 0; i < count; ++i) {
        const auto idx = selection.sequential ? static_cast<uint32_t>(i) : selection.ids[i];
        if (idx >= types_.size() || !types_[idx]) continue;
        const auto pi = pathIndices_[idx];
        if (selection.sequential && options_.enablePathIndex && idx != rootId && !selection.contains(pi)) continue;
        const auto lower = makeFullPath(directoryKey(pathPool_, pi), namePool_.view(idx));
        if (exact ? atOrBelow(makeFullPath(pathPool_.view(pi), origNamePool_.view(idx)), root)
                  : atOrBelow(lower, lowerPrefix)) removeIdx(idx, lower);
        // The caller can rotate the WAL only after we release the write
        // lock. It will resolve a new set of IDs after each such checkpoint.
        if (more && logged >= 8 * 1024 * 1024) {
            *more = true;
            break;
        }
    }

    if (selection.dense && removed) {
        // Erasing a directory one ID at a time repeatedly shifts the same
        // long postings. Filter each record list once under the original
        // mutation lock. Path trigrams contain directory IDs, not file IDs.
        auto dead = [&](uint32_t id) { return id >= types_.size() || !types_[id]; };
        auto prune = [&](auto& index) {
            for (auto it = index.begin(); it != index.end();) {
                std::erase_if(it->second, dead);
                if (it->second.empty()) it = index.erase(it);
                else ++it;
            }
        };
        prune(nameTrigramIndex_);
        prune(pinyinInitialsTrigramIndex_);
        prune(extensionIndex_);
        prune(cjkBigramIndex_);
        mappedRecords_ = 0;
        for (auto& children : pathIdxToRecords_) {
            std::erase_if(children, dead);
            mappedRecords_ += children.size();
        }
        ++subtreeGeneration_;
    }
    if (!replacements) return removed;

    // Keep removal and insertion under the same lock and preserve WAL order.
    for (auto& record : *replacements) {
        uint32_t newIdx = static_cast<uint32_t>(types_.size());
        std::string fullPath = makeFullPath(record.path, record.name);
        std::string lower = me::toLower(record.name);

        if (wal_) wal_->append(WALOp::Update, fullPath, record);

        uint32_t pIdx = internPath(record.path);
        if (!phase2Pending_.load(std::memory_order_acquire) &&
            pIdx >= pathIdxToRecords_.size()) {
            ensurePathTrigramsForPathIdx(pIdx);
        }
        record.path.clear();
        record.path.shrink_to_fit();

        origNamePool_.append(record.name);
        appendPinyinInitialsForRecordUnlocked(newIdx, record.name);
        pushRecord(std::move(record));
        namePool_.append(lower);
        pathIndices_.push_back(pIdx);
        setPathIndexUnlocked(me::toLower(fullPath), newIdx);
        addPathTrigramsForRecord(newIdx);
        if (!phase2Pending_.load(std::memory_order_acquire)) {
            addTrigramsForRecord(newIdx, namePool_.data(newIdx), namePool_.length(newIdx));
            addPinyinInitialsForRecord(newIdx);
            addExtensionForRecord(newIdx);
            addCJKBigramsForRecord(newIdx, namePool_.data(newIdx), namePool_.length(newIdx));
        }
        if (newIdx / kRecordsPerPage >= dirtyPages_.size()) {
            dirtyPages_.resize(newIdx / kRecordsPerPage + 1, false);
        }
        markPageDirty(newIdx);
        liveCount_.fetch_add(1, std::memory_order_relaxed);
    }

    rebuildRecentCache();

    return removed;
}

void SearchEngine::updateByPathUnlocked(const std::string& fullPath, FileRecord&& updated) {
    if (wal_) wal_->append(WALOp::Update, fullPath, updated);

    const auto lowerFull = me::toLower(fullPath);
    const uint32_t idx = findIndexForLowerPathUnlocked(lowerFull);
    const uint32_t newIdx = static_cast<uint32_t>(types_.size());
    const bool samePath = idx != UINT32_MAX &&
        origNamePool_.view(idx) == updated.name && pathPool_.view(pathIndices_[idx]) == updated.path;
    // A metadata-only repair still gets a fresh ID in the original operation
    // order. Reuse the folded name and overwrite the hash winner before
    // tombstoning its pool entry. This also retains any collision chain.
    const auto lower = samePath ? namePool_.str(idx) : me::toLower(updated.name);
    const auto newFullPath = samePath ? std::string{} : makeFullPath(updated.path, updated.name);
    const bool pending = phase2Pending_.load(std::memory_order_acquire);
    if (idx != UINT32_MAX) {
        const time_t oldModTime = static_cast<time_t>(modTimes_[idx]);
        if (!pending) {
            removeTrigramsForRecord(idx);
            removePinyinInitialsForRecord(idx);
            removeExtensionForRecord(idx);
            removeCJKBigramsForRecord(idx, namePool_.data(idx), namePool_.length(idx));
        }
        removePathTrigramsForRecord(idx);
        if (samePath) setPathIndexUnlocked(lowerFull, newIdx);
        else erasePathIndexUnlocked(lowerFull);
        tombstoneAt(idx);
        liveCount_.fetch_sub(1, std::memory_order_relaxed);
        removeFromRecentCache(idx, oldModTime);
    }

    // Intern path before moving record
    uint32_t pIdx = internPath(updated.path);
    if (!phase2Pending_.load(std::memory_order_acquire) &&
        pIdx >= pathIdxToRecords_.size()) {
        ensurePathTrigramsForPathIdx(pIdx);
    }
    updated.path.clear();
    updated.path.shrink_to_fit();

    origNamePool_.append(updated.name);
    appendPinyinInitialsForRecordUnlocked(newIdx, updated.name);
    pushRecord(std::move(updated));
    namePool_.append(lower);
    pathIndices_.push_back(pIdx);
    if (!samePath) setPathIndexUnlocked(newFullPath == fullPath ? lowerFull : me::toLower(newFullPath), newIdx);
    addPathTrigramsForRecord(newIdx);
    if (!phase2Pending_.load(std::memory_order_acquire)) {
        addTrigramsForRecord(newIdx, namePool_.data(newIdx), namePool_.length(newIdx));
        addPinyinInitialsForRecord(newIdx);
        addExtensionForRecord(newIdx);
        addCJKBigramsForRecord(newIdx, namePool_.data(newIdx), namePool_.length(newIdx));
    }
    if (newIdx / kRecordsPerPage >= dirtyPages_.size()) {
        dirtyPages_.resize(newIdx / kRecordsPerPage + 1, false);
    }
    markPageDirty(newIdx);
    liveCount_.fetch_add(1, std::memory_order_relaxed);
    addToRecentCache(newIdx, static_cast<time_t>(modTimes_[newIdx]));
}

void SearchEngine::updateByPath(const std::string& fullPath, FileRecord&& updated) {
    std::unique_lock lock(mutex_);
    updateByPathUnlocked(fullPath, std::move(updated));
}

void SearchEngine::batchMutate(std::vector<MutationOp>&& ops) {
    if (ops.empty()) return;

    // Yield at the earlier of the operation cap and the elapsed-time
    // budget. A single operation (including an fsync) is never split.
    constexpr size_t kChunkSize = 300;
    const size_t total = ops.size();
    ME_COUNT(operations, total);

    for (size_t offset = 0; offset < total;) {
        const size_t end = std::min(offset + kChunkSize, total);
        ME_TIMESTAMP(requested);
        std::unique_lock lock(mutex_);
        ME_TIMESTAMP(acquired);
        ME_ELAPSED(lock_wait_ns, requested, acquired);
        {
            IndexWAL::Batch walBatch(wal_.get());
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2);
            while (offset < end) {
                auto& op = ops[offset++];
                if (op.type == MutationOp::REMOVE) {
                    removeByPathUnlocked(op.path);
                } else {
                    updateByPathUnlocked(op.path, std::move(op.record));
                }
                if (offset < end && std::chrono::steady_clock::now() >= deadline) break;
            }
        }
        ME_ELAPSED(lock_held_ns, acquired, std::chrono::steady_clock::now());
    }
}

std::unordered_map<uint32_t, uint32_t> SearchEngine::compactRecords() {
    return compactRecordsWithContent(nullptr);
}

std::unordered_map<uint32_t, uint32_t> SearchEngine::compactRecordsWithContent(ContentIndex* content) {
    // ── Phase 1: Snapshot under shared_lock ──
    // Queries continue unblocked during snapshot copy.
    std::vector<uint8_t> snapTypes;
    std::vector<uint64_t> snapSizes;
    std::vector<int64_t> snapModTimes;
    std::vector<int64_t> snapBirthTimes;
    std::vector<int64_t> snapAccessTimes;
    std::vector<uint64_t> snapInodes;
    std::vector<int32_t> snapDevIds;
    StringPool snapNamePool;
    StringPool snapOrigNamePool;
    std::vector<uint32_t> snapPathIndices;
    StringPool snapPathPool;
    uint64_t generation, epoch;
    uint32_t live;
    uint32_t snapSize;
    {
        std::shared_lock lock(mutex_);
        generation = compactionGeneration();
        epoch = phase2Epoch_;
        live = liveCount_.load(std::memory_order_relaxed);
        if (live == types_.size()) return {}; // nothing to compact
        snapTypes = types_;
        snapSizes = sizes_;
        snapModTimes = modTimes_;
        snapBirthTimes = birthTimes_;
        snapAccessTimes = accessTimes_;
        snapInodes = inodes_;
        snapDevIds = devIds_;
        snapNamePool = namePool_;
        snapOrigNamePool = origNamePool_;
        snapPathIndices = pathIndices_;
        snapPathPool = pathPool_;
        snapSize = static_cast<uint32_t>(types_.size());
    }

    LOG_INFO("SearchEngine", "COW compaction Phase 2: building compacted data from "
             << snapSize << " records");

    // ── Phase 2: Build compacted data (no lock held) ──
    // Mutations (addRecord/removeByPath/updateByPath/batchRescanPrefix) continue
    // on the live data; they will be replayed in Phase 3.
    std::unordered_map<uint32_t, uint32_t> remap;
    remap.reserve(live);
    // Build the final hash table using old IDs first. Duplicates are retired
    // in the private snapshot; collisions retain distinct full paths.
    std::unordered_map<uint64_t, uint32_t> cdPathIndex;
    std::unordered_map<uint64_t, std::vector<uint32_t>> cdPathIndexCollisions;
    if (options_.enablePathIndex) {
        cdPathIndex.reserve(live);
        const auto key = [&](uint32_t i) {
            return me::toLower(makeFullPath(snapPathPool.view(snapPathIndices[i]),
                                            snapOrigNamePool.view(i)));
        };
        std::vector<uint64_t> prefixes(snapPathPool.entryCount());
        std::vector<bool> ascii(prefixes.size());
        for (uint32_t i = 0; i < prefixes.size(); ++i) {
            auto parent = directoryKey(snapPathPool, i);
            ascii[i] = std::all_of(parent.begin(), parent.end(), [](unsigned char ch) { return ch < 128; });
            if (!parent.empty() && parent.back() != '/') parent.push_back('/');
            prefixes[i] = hashLowerFullPath(parent);
        }
        for (uint32_t i = 0; i < snapSize; ++i) {
            if (!snapTypes[i]) continue;
            const auto parent = snapPathIndices[i];
            const auto hash = ascii[parent] ? continuePathHash(prefixes[parent], snapNamePool.view(i))
                                            : hashLowerFullPath(key(i));
            auto [it, inserted] = cdPathIndex.try_emplace(hash, i);
            if (inserted) continue;
            const auto path = key(i);
            auto replace = [&](uint32_t& prior) {
                if (key(prior) != path) return false;
                snapTypes[prior] = 0;
                prior = i;
                return true;
            };
            if (replace(it->second)) continue;
            auto& overflow = cdPathIndexCollisions[hash];
            if (!std::any_of(overflow.begin(), overflow.end(), replace)) overflow.push_back(i);
        }
    }

    std::vector<uint8_t> cdTypes;
    std::vector<uint64_t> cdSizes;
    std::vector<int64_t> cdModTimes;
    std::vector<int64_t> cdBirthTimes;
    std::vector<int64_t> cdAccessTimes;
    std::vector<uint64_t> cdInodes;
    std::vector<int32_t> cdDevIds;
    cdTypes.reserve(live);
    cdSizes.reserve(live);
    cdModTimes.reserve(live);
    cdBirthTimes.reserve(live);
    cdAccessTimes.reserve(live);
    cdInodes.reserve(live);
    cdDevIds.reserve(live);
    StringPool cdNamePool;
    StringPool cdOrigNamePool;
    std::vector<uint32_t> cdPathIndices;
    cdPathIndices.reserve(live);
    StringPool cdPathPool;
    std::unordered_map<std::string, uint32_t> cdPathLookup;
    std::unordered_map<std::string, uint32_t> cdLowerPathLookup;
    std::vector<uint32_t> newParents(snapPathPool.entryCount(), UINT32_MAX);
    for (uint32_t i = 0; i < snapSize; ++i) {
        if (snapTypes[i] == 0) continue;
        uint32_t newIdx = static_cast<uint32_t>(cdTypes.size());
        remap[static_cast<uint32_t>(i)] = newIdx;
        auto& newPIdx = newParents[snapPathIndices[i]];
        if (newPIdx == UINT32_MAX) {
            const auto parent = snapPathPool.str(snapPathIndices[i]);
            auto [it, added] = cdPathLookup.try_emplace(parent, cdPathPool.entryCount());
            newPIdx = it->second;
            if (added) {
                cdPathPool.append(parent);
                cdLowerPathLookup[me::toLower(parent)] = newPIdx;
            }
        }
        // Copy name from snapshot pool into compacted pool
        cdOrigNamePool.append(snapOrigNamePool.data(i), snapOrigNamePool.length(i));
        cdNamePool.append(snapNamePool.data(i), snapNamePool.length(i));
        cdPathIndices.push_back(newPIdx);
        cdTypes.push_back(snapTypes[i]);
        cdSizes.push_back(snapSizes[i]);
        cdModTimes.push_back(snapModTimes[i]);
        cdBirthTimes.push_back(i < snapBirthTimes.size() ? snapBirthTimes[i] : 0);
        cdAccessTimes.push_back(i < snapAccessTimes.size() ? snapAccessTimes[i] : 0);
        cdInodes.push_back(snapInodes[i]);
        cdDevIds.push_back(snapDevIds[i]);
    }
    uint32_t cdLiveCount = static_cast<uint32_t>(cdTypes.size());

    for (auto& [hash, id] : cdPathIndex) id = remap.at(id);
    for (auto& [hash, ids] : cdPathIndexCollisions)
        for (auto& id : ids) id = remap.at(id);

    // Build trigram index, path trigram index, extension index, and recent cache outside any lock
    auto secondary = buildSecondaryIndices(cdTypes, cdNamePool, cdOrigNamePool, cdPathPool, true);
    std::vector<std::vector<uint32_t>> cdPathIdxToRecords;
    std::vector<std::vector<uint32_t>> cdDirectoryRuns;
    if (options_.enablePathTrigramIndex) {
        cdPathIdxToRecords = buildPathIdxToRecordsFromData(cdTypes, cdPathIndices, cdPathPool.entryCount());
        if (!cdPathIdxToRecords.empty()) cdDirectoryRuns.push_back(sortedDirectories(cdPathPool));
    }
    auto cdRecentCache = buildRecentCacheFromData(cdTypes, cdModTimes, kRecentCacheSize);

    LOG_INFO("SearchEngine", "COW compaction Phase 3: swapping data, compacted "
             << snapSize << " -> " << cdLiveCount << " records");

    // ── Phase 3: Swap + replay under unique_lock ──
    // This lock is held only long enough to move data and replay the small
    // number of mutations that occurred during Phase 2 (~milliseconds).
    {
        // Neither index is locked during the COW build. Take both at the
        // ID switch so readers cannot pair old content IDs with new rows.
        std::unique_lock lock(mutex_, std::defer_lock);
        std::unique_lock<std::shared_mutex> contentLock;
        if (content) {
            contentLock = std::unique_lock(content->mutex_, std::defer_lock);
            std::lock(lock, contentLock);
        } else {
            lock.lock();
        }

        if (compactionGeneration() != generation || phase2Epoch_ != epoch || types_.size() < snapSize) return {};
        // Move out current (mutated-during-Phase2) state
        auto oldTypes = std::move(types_);
        auto oldSizes = std::move(sizes_);
        auto oldModTimes = std::move(modTimes_);
        auto oldBirthTimes = std::move(birthTimes_);
        auto oldAccessTimes = std::move(accessTimes_);
        auto oldInodes = std::move(inodes_);
        auto oldDevIds = std::move(devIds_);
        auto oldOrigNamePool = std::move(origNamePool_);
        auto oldNamePool = std::move(namePool_);
        auto oldPathIndices = std::move(pathIndices_);
        auto oldPathPool = std::move(pathPool_);
        auto oldPathLookup = std::move(pathLookup_);
        auto oldLowerPathLookup = std::move(lowerPathLookup_);

        // Install compacted data
        types_ = std::move(cdTypes);
        sizes_ = std::move(cdSizes);
        modTimes_ = std::move(cdModTimes);
        birthTimes_ = std::move(cdBirthTimes);
        accessTimes_ = std::move(cdAccessTimes);
        inodes_ = std::move(cdInodes);
        devIds_ = std::move(cdDevIds);
        origNamePool_ = std::move(cdOrigNamePool);
        namePool_ = std::move(cdNamePool);
        pathIndices_ = std::move(cdPathIndices);
        pathPool_ = std::move(cdPathPool);
        pathLookup_ = std::move(cdPathLookup);
        lowerPathLookup_ = std::move(cdLowerPathLookup);
        // Free the previous hash tables and posting lists after releasing the lock.
        pathIndex_.swap(cdPathIndex);
        pathIndexCollisions_.swap(cdPathIndexCollisions);
        installSecondaryIndices(std::move(secondary));
        pathIdxToRecords_.swap(cdPathIdxToRecords);
        directoryRuns_.swap(cdDirectoryRuns);
        mappedRecords_ = options_.enablePathTrigramIndex ? cdLiveCount : 0;
        ++subtreeGeneration_;
        recentCache_ = std::move(cdRecentCache);

        // Delete before appending, or erasing a replaced path removes
        // the *new* winner from the lookup table. The new pools are ready.
        phase2Pending_.store(false, std::memory_order_release);
        // Replay tombstones: compacted records that were removed during Phase 2
        uint32_t replayedDeletes = 0;
        {
            for (const auto& [oldIdx, newIdx] : remap) {
                if (oldIdx >= oldTypes.size() || oldTypes[oldIdx] != 0) continue;
                if (newIdx >= types_.size() || types_[newIdx] == 0) continue;
                std::string path = makeFullPath(directoryKey(pathPool_, pathIndices_[newIdx]),
                                                namePool_.view(newIdx));
                removeTrigramsForRecord(newIdx);
                removePinyinInitialsForRecord(newIdx);
                removePathTrigramsForRecord(newIdx);
                removeExtensionForRecord(newIdx);
                removeCJKBigramsForRecord(newIdx, namePool_.data(newIdx), namePool_.length(newIdx));
                time_t oldMod = static_cast<time_t>(modTimes_[newIdx]);
                erasePathIndexUnlocked(path);
                tombstoneAt(newIdx);
                removeFromRecentCache(newIdx, oldMod);
                cdLiveCount--;
                replayedDeletes++;
            }
        }

        // Replay new records appended during Phase 2
        uint32_t replayedAdds = 0;
        for (size_t i = snapSize; i < oldTypes.size(); i++) {
            if (oldTypes[i] == 0) continue;
            uint32_t newIdx = static_cast<uint32_t>(types_.size());
            std::string origPath = oldPathPool.str(oldPathIndices[i]);
            uint32_t pIdx = internPath(origPath);
            if (pIdx >= pathIdxToRecords_.size()) {
                ensurePathTrigramsForPathIdx(pIdx);
            }
            std::string origName = oldOrigNamePool.str(i);
            std::string fullPath = me::toLower(makeFullPath(origPath, origName));
            // Copy name from old pool into current pool
            origNamePool_.append(oldOrigNamePool.data(i), oldOrigNamePool.length(i));
            namePool_.append(oldNamePool.data(i), oldNamePool.length(i));
            appendPinyinInitialsForRecordUnlocked(newIdx, origName);
            setPathIndexUnlocked(fullPath, newIdx);
            pathIndices_.push_back(pIdx);
            addTrigramsForRecord(newIdx, namePool_.data(newIdx), namePool_.length(newIdx));
            addPinyinInitialsForRecord(newIdx);
            addToRecentCache(newIdx, static_cast<time_t>(oldModTimes[i]));
            // Push SoA columns for replayed record
            types_.push_back(oldTypes[i]);
            sizes_.push_back(oldSizes[i]);
            modTimes_.push_back(oldModTimes[i]);
            birthTimes_.push_back(i < oldBirthTimes.size() ? oldBirthTimes[i] : 0);
            accessTimes_.push_back(i < oldAccessTimes.size() ? oldAccessTimes[i] : 0);
            inodes_.push_back(oldInodes[i]);
            devIds_.push_back(oldDevIds[i]);
            addPathTrigramsForRecord(newIdx);
            addExtensionForRecord(newIdx);
            addCJKBigramsForRecord(newIdx, namePool_.data(newIdx), namePool_.length(newIdx));
            remap.emplace(static_cast<uint32_t>(i), newIdx);
            cdLiveCount++;
            replayedAdds++;
        }

        liveCount_.store(cdLiveCount, std::memory_order_relaxed);
        compactionGen_.fetch_add(1, std::memory_order_relaxed);
        // File-name queries can resume while content postings are rebuilt.
        lock.unlock();
        if (content) {
            content->remapFileIndicesUnlocked(remap);
            contentLock.unlock();
        }

        LOG_INFO("SearchEngine", "COW compaction done: replayed " << replayedAdds
                 << " adds, " << replayedDeletes << " deletes, live=" << cdLiveCount);
    }

    fullRewriteNeeded_.store(true, std::memory_order_relaxed);

    return remap;
}

void SearchEngine::attachWAL(std::shared_ptr<IndexWAL> wal) {
    std::unique_lock lock(mutex_);
    wal_ = std::move(wal);
}

void SearchEngine::detachWAL() {
    std::unique_lock lock(mutex_);
    wal_.reset();
}

std::vector<uint32_t> SearchEngine::recentIndices(uint32_t count) const {
    std::shared_lock lock(mutex_);
    count = std::min(count, liveCount_.load(std::memory_order_relaxed));
    std::vector<uint32_t> result;
    result.reserve(count);
    if (count > recentCache_.size()) {
        // Keep the small default query cached. Larger user-selected limits use
        // a bounded heap, without copying or sorting the entire file index.
        std::vector<RecentEntry> newest;
        newest.reserve(count);
        for (size_t i = 0; i < types_.size(); ++i) {
            if (types_[i] == 0) continue;
            RecentEntry entry{static_cast<time_t>(modTimes_[i]), static_cast<uint32_t>(i)};
            if (newest.size() < count) {
                newest.push_back(entry);
                std::push_heap(newest.begin(), newest.end());
            } else if (entry < newest.front()) {
                std::pop_heap(newest.begin(), newest.end());
                newest.back() = entry;
                std::push_heap(newest.begin(), newest.end());
            }
        }
        std::sort_heap(newest.begin(), newest.end());
        for (const auto& entry : newest) result.push_back(entry.index);
        return result;
    }
    auto it = recentCache_.begin();
    for (uint32_t i = 0; i < count; ++i, ++it) {
        result.push_back(it->index);
    }
    return result;
}

std::set<SearchEngine::RecentEntry>
SearchEngine::buildRecentCacheFromData(const std::vector<uint8_t>& types,
                                       const std::vector<int64_t>& modTimes,
                                       uint32_t cacheSize) {
    std::vector<RecentEntry> newest;
    newest.reserve(cacheSize);
    for (size_t i = 0; i < types.size(); i++) {
        if (types[i] == 0) continue;
        RecentEntry entry{static_cast<time_t>(modTimes[i]), static_cast<uint32_t>(i)};
        if (newest.size() < cacheSize) {
            newest.push_back(entry);
            std::push_heap(newest.begin(), newest.end());
        } else if (!newest.empty() && entry < newest.front()) {
            std::pop_heap(newest.begin(), newest.end());
            newest.back() = entry;
            std::push_heap(newest.begin(), newest.end());
        }
    }
    return {newest.begin(), newest.end()};
}

void SearchEngine::rebuildRecentCache() {
    recentCache_ = buildRecentCacheFromData(types_, modTimes_, kRecentCacheSize);
}

void SearchEngine::addToRecentCache(uint32_t idx, time_t modTime) {
    recentCache_.insert({modTime, idx});
    if (recentCache_.size() > kRecentCacheSize) {
        recentCache_.erase(std::prev(recentCache_.end()));
    }
}

void SearchEngine::removeFromRecentCache(uint32_t idx, time_t modTime) {
    recentCache_.erase({modTime, idx});
}

uint32_t SearchEngine::indexForPath(const std::string& fullPath) const {
    std::shared_lock lock(mutex_);
    return findIndexForLowerPathUnlocked(me::toLower(fullPath));
}

std::vector<FileRecord> SearchEngine::exportRecords() const {
    std::shared_lock lock(mutex_);
    std::vector<FileRecord> result;
    result.reserve(liveCount_.load(std::memory_order_relaxed));
    for (size_t i = 0; i < types_.size(); i++) {
        if (types_[i] == 0) continue; // skip tombstones
        FileRecord r;
        r.name = origNamePool_.str(i);
        r.type = types_[i];
        r.size = sizes_[i];
        r.modTime = static_cast<time_t>(modTimes_[i]);
        r.birthTime = i < birthTimes_.size() ? static_cast<time_t>(birthTimes_[i]) : 0;
        r.accessTime = i < accessTimes_.size() ? static_cast<time_t>(accessTimes_[i]) : 0;
        r.inode = inodes_[i];
        r.devId = devIds_[i];
        r.path = pathPool_.str(pathIndices_[i]);
        result.push_back(std::move(r));
    }
    return result;
}

void SearchEngine::replayWALEntries(std::vector<WALEntry>&& entries) {
    if (entries.empty()) return;

    std::unique_lock lock(mutex_);

    for (auto& e : entries) {
        std::string lowerFull = me::toLower(e.fullPath);

        switch (e.op) {
        case WALOp::Add: {
            // If path already exists (duplicate Add), tombstone old record first
            uint32_t oldIdx = findIndexForLowerPathUnlocked(lowerFull);
            if (oldIdx != UINT32_MAX) {
                removeTrigramsForRecord(oldIdx);
                removePinyinInitialsForRecord(oldIdx);
                removePathTrigramsForRecord(oldIdx);
                removeExtensionForRecord(oldIdx);
                removeCJKBigramsForRecord(oldIdx, namePool_.data(oldIdx), namePool_.length(oldIdx));
                erasePathIndexUnlocked(lowerFull);
                tombstoneAt(oldIdx);
                liveCount_.fetch_sub(1, std::memory_order_relaxed);
            }

            uint32_t idx = static_cast<uint32_t>(types_.size());
            std::string lower = me::toLower(e.record.name);
            uint32_t pIdx = internPath(e.record.path);
            if (!phase2Pending_.load(std::memory_order_acquire) &&
                pIdx >= pathIdxToRecords_.size()) {
                ensurePathTrigramsForPathIdx(pIdx);
            }
            e.record.path.clear();
            e.record.path.shrink_to_fit();

            origNamePool_.append(e.record.name);
            appendPinyinInitialsForRecordUnlocked(idx, e.record.name);
            pushRecord(std::move(e.record));
            namePool_.append(lower);
            pathIndices_.push_back(pIdx);
            setPathIndexUnlocked(lowerFull, idx);
            addPathTrigramsForRecord(idx);
            if (!phase2Pending_.load(std::memory_order_acquire)) {
                addTrigramsForRecord(idx, namePool_.data(idx), namePool_.length(idx));
                addPinyinInitialsForRecord(idx);
                addExtensionForRecord(idx);
                addCJKBigramsForRecord(idx, namePool_.data(idx), namePool_.length(idx));
            }
            if (idx / kRecordsPerPage >= dirtyPages_.size()) {
                dirtyPages_.resize(idx / kRecordsPerPage + 1, false);
            }
            markPageDirty(idx);
            liveCount_.fetch_add(1, std::memory_order_relaxed);
            break;
        }
        case WALOp::Remove: {
            uint32_t idx = findIndexForLowerPathUnlocked(lowerFull);
            if (idx == UINT32_MAX) break; // silently ignore
            removeTrigramsForRecord(idx);
            removePinyinInitialsForRecord(idx);
            removePathTrigramsForRecord(idx);
            removeExtensionForRecord(idx);
            removeCJKBigramsForRecord(idx, namePool_.data(idx), namePool_.length(idx));
            erasePathIndexUnlocked(lowerFull);
            tombstoneAt(idx);
            liveCount_.fetch_sub(1, std::memory_order_relaxed);
            break;
        }
        case WALOp::Update: {
            // Remove old record if exists
            uint32_t oldIdx = findIndexForLowerPathUnlocked(lowerFull);
            if (oldIdx != UINT32_MAX) {
                removeTrigramsForRecord(oldIdx);
                removePinyinInitialsForRecord(oldIdx);
                removePathTrigramsForRecord(oldIdx);
                removeExtensionForRecord(oldIdx);
                removeCJKBigramsForRecord(oldIdx, namePool_.data(oldIdx), namePool_.length(oldIdx));
                erasePathIndexUnlocked(lowerFull);
                tombstoneAt(oldIdx);
                liveCount_.fetch_sub(1, std::memory_order_relaxed);
            }
            // Add updated record
            uint32_t newIdx = static_cast<uint32_t>(types_.size());
            std::string lower = me::toLower(e.record.name);
            uint32_t pIdx = internPath(e.record.path);
            if (!phase2Pending_.load(std::memory_order_acquire) &&
                pIdx >= pathIdxToRecords_.size()) {
                ensurePathTrigramsForPathIdx(pIdx);
            }
            e.record.path.clear();
            e.record.path.shrink_to_fit();

            origNamePool_.append(e.record.name);
            appendPinyinInitialsForRecordUnlocked(newIdx, e.record.name);
            pushRecord(std::move(e.record));
            namePool_.append(lower);
            pathIndices_.push_back(pIdx);
            setPathIndexUnlocked(lowerFull, newIdx);
            addPathTrigramsForRecord(newIdx);
            if (!phase2Pending_.load(std::memory_order_acquire)) {
                addTrigramsForRecord(newIdx, namePool_.data(newIdx), namePool_.length(newIdx));
                addPinyinInitialsForRecord(newIdx);
                addExtensionForRecord(newIdx);
                addCJKBigramsForRecord(newIdx, namePool_.data(newIdx), namePool_.length(newIdx));
            }
            if (newIdx / kRecordsPerPage >= dirtyPages_.size()) {
                dirtyPages_.resize(newIdx / kRecordsPerPage + 1, false);
            }
            markPageDirty(newIdx);
            liveCount_.fetch_add(1, std::memory_order_relaxed);
            break;
        }
        }
    }

    rebuildRecentCache();
}
