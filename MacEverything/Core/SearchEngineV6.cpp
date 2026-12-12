#include "SearchEngine.h"
#include "StringUtils.h"
#include "Logger.h"
#include <algorithm>
#include <thread>
#ifdef __APPLE__
#include <mach/mach.h>
#endif

// ---------------------------------------------------------------------------
// v6 Flat SoA: loadRecordsV6, completePhase2, snapshotForV6
// ---------------------------------------------------------------------------

void SearchEngine::loadRecordsV6(StringPool&& origNamePool,
                                  StringPool&& namePool,
                                  std::vector<uint32_t>&& pathIndices,
                                  StringPool&& pathPool,
                                  std::vector<uint8_t>&& types,
                                  std::vector<uint64_t>&& sizes,
                                  std::vector<int64_t>&& modTimes,
                                  std::vector<uint64_t>&& inodes,
                                  std::vector<int32_t>&& devIds,
                                  std::vector<int64_t>&& birthTimes,
                                  std::vector<int64_t>&& accessTimes) {
    std::unique_lock lock(mutex_);

    uint32_t n = origNamePool.entryCount();

    // Install SoA columns directly (zero-copy from v6 file)
    origNamePool_ = std::move(origNamePool);
    namePool_ = std::move(namePool);
    pinyinInitialsPool_.clear();
    pinyinInitialsTrigramIndex_.clear();
    // A reused engine must not consult postings from the previous snapshot.
    // All queries use the linear matcher until this generation is published.
    nameTrigramIndex_.clear();
    pathTrigramIndex_.clear();
    extensionIndex_.clear();
    cjkBigramIndex_.clear();
    pathIdxToRecords_.clear();
    pathIndices_ = std::move(pathIndices);
    pathPool_ = std::move(pathPool);
    types_ = std::move(types);
    sizes_ = std::move(sizes);
    modTimes_ = std::move(modTimes);
    // Fill with zeros if loading older v6 file that lacks these columns
    if (birthTimes.size() == n) {
        birthTimes_ = std::move(birthTimes);
    } else {
        birthTimes_.assign(n, 0);
    }
    if (accessTimes.size() == n) {
        accessTimes_ = std::move(accessTimes);
    } else {
        accessTimes_.assign(n, 0);
    }
    inodes_ = std::move(inodes);
    devIds_ = std::move(devIds);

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

    const uint32_t actualLive = rebuildPathIndexUnlocked();

    liveCount_.store(actualLive, std::memory_order_relaxed);
    // Startup reconciliation and WAL replay need complete child lists before
    // the path trigram accelerator is available.
    rebuildPathIdxToRecords();

    // Recent results are part of the launch-critical surface, not a secondary
    // search accelerator. Build this bounded cache now so an empty search can
    // render immediately instead of linearly scanning every cached record.
    rebuildRecentCache();

    // Phase 2: defer trigram index building to background
    phase2Pending_.store(true, std::memory_order_release);
    ++phase2Epoch_;

    // Initialize dirty page bitmap
    uint32_t pageCount = (n + kRecordsPerPage - 1) / kRecordsPerPage;
    dirtyPages_.assign(pageCount, false);
    fullRewriteNeeded_.store(false, std::memory_order_relaxed);

    LOG_INFO("SearchEngine", "loadRecordsV6: loaded " << n << " records (" << actualLive
             << " live), Phase 2 pending");
}

void SearchEngine::completePhase2() {
    // Concurrent refreshes share a single build without holding the query lock.
    std::lock_guard buildLock(phase2BuildMutex_);
    bool allowParallel = true;
    if (!phase2Pending_.load(std::memory_order_acquire)) return;

    {
        std::shared_lock lock(mutex_);
        // Peak transient footprint of completePhase2(): the lightweight snapshot
        // (types/modTimes/string pools/path indices) plus all secondary indices
        // (name/pinyin/path trigrams, extension, CJK bigram).
        // ~200 B/record was the measured peak across our test corpora; it is a
        // rough upper bound, not an exact figure.
        constexpr uint64_t kEstimatedBytesPerRecord = 200;
        // Only build when the estimate fits within this fraction of reclaimable
        // memory, leaving headroom for the rest of the process and the OS.
        constexpr uint64_t kMemoryBudgetNumerator = 7;
        constexpr uint64_t kMemoryBudgetDenominator = 10;

        uint64_t recordCount = types_.size();
        uint64_t estimatedBytes = recordCount * kEstimatedBytesPerRecord;
#ifdef __APPLE__
        vm_statistics64_data_t vmstat;
        mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
        uint64_t availableBytes = 0;
        if (host_statistics64(mach_host_self(), HOST_VM_INFO64,
                              reinterpret_cast<host_info64_t>(&vmstat), &count) == KERN_SUCCESS) {
            // Reclaimable pages on macOS: free pages, plus pages the VM can hand
            // back without paging to disk — inactive (compressible under memory
            // pressure), speculative (read-ahead, dropped first), and purgeable
            // (volatile caches). Counting only free+inactive understated what is
            // actually available and caused false skips; including speculative
            // and purgeable tracks real availability more closely.
            uint64_t availablePages = static_cast<uint64_t>(vmstat.free_count)
                                    + vmstat.inactive_count
                                    + vmstat.speculative_count
                                    + vmstat.purgeable_count;
            availableBytes = availablePages * vm_page_size;
        }
        // Close to the memory ceiling, avoid concurrent table reallocations.
        allowParallel = availableBytes == 0 || estimatedBytes <= availableBytes / 2;
        if (availableBytes > 0 &&
            estimatedBytes > availableBytes * kMemoryBudgetNumerator / kMemoryBudgetDenominator) {
            LOG_WARN("SearchEngine", "Phase 2 skipped: need ~" << (estimatedBytes >> 20)
                     << "MB but only ~" << (availableBytes >> 20)
                     << "MB available. Keeping Phase 2 pending to avoid partial indices.");
            return;
        }
#else
        (void)estimatedBytes;
#endif
    }

    LOG_INFO("SearchEngine", "Phase 2: building trigram indices in background...");

    // Snapshot data needed for building indices (under shared lock)
    // Only snapshot types_ (lightweight ~5MB for 5.5M records) instead of
    // the full SoA data (~440MB if using FileRecord structs).
    std::vector<uint8_t> snapTypes;
    StringPool snapNamePool;
    StringPool snapOrigNamePool;
    StringPool snapPathPool;
    uint32_t snapPathPoolSize;
    uint32_t snapSize;
    uint32_t indexedLive;
    uint64_t epoch;
    uint64_t compaction;
    {
        std::shared_lock lock(mutex_);
        if (!isPhase2Pending()) return;
        epoch = phase2Epoch_;
        compaction = compactionGeneration();
        indexedLive = liveCount_.load(std::memory_order_relaxed);
        snapTypes = types_;
        snapNamePool = namePool_;
        if (options_.enablePinyinInitials) snapOrigNamePool = origNamePool_;
        if (options_.enablePathTrigramIndex) {
            snapPathPool = pathPool_;
        }
        snapPathPoolSize = pathPool_.entryCount();
        snapSize = static_cast<uint32_t>(types_.size());
    }

    auto next = buildSecondaryIndices(snapTypes, snapNamePool, snapOrigNamePool, snapPathPool,
                                     allowParallel);
    auto stillCurrent = [&] {
        return isPhase2Pending() && phase2Epoch_ == epoch && compactionGeneration() == compaction;
    };

    // Pending updates only append new IDs or retire old ones. Copy bounded
    // batches under a reader lock, then derive their keys outside the lock.
    // A continuously mutating volume cannot starve the final publication.
    uint32_t processed = snapSize;
    for (unsigned pass = 0; pass < 8; ++pass) {
        std::vector<SecondaryTail> tail;
        {
            std::shared_lock lock(mutex_);
            if (!stillCurrent()) return;
            const auto end = std::min<size_t>(types_.size(), size_t(processed) + 2048);
            if (end == processed) break;
            tail.reserve(end - processed);
            for (uint32_t i = processed; i < end; ++i) {
                tail.push_back({namePool_.str(i),
                                options_.enablePinyinInitials ? origNamePool_.str(i) : std::string{},
                                types_[i] != 0});
            }
        }
        extendSecondaryIndices(next, processed, tail);
        for (const auto& row : tail) {
            if (row.live) ++indexedLive;
            ++processed;
        }
    }

    // Late deletes are also filtered by the authoritative types_ column on
    // every query. Remove retired IDs from the snapshot outside the write lock.
    std::vector<uint8_t> liveTypes;
    {
        std::shared_lock lock(mutex_);
        if (!stillCurrent()) return;
        // Every replacement also appends a new ID. If all appended IDs
        // have caught up and the count still matches, none were retired.
        if (processed != types_.size() || indexedLive != liveCount_.load(std::memory_order_relaxed))
            liveTypes.assign(types_.begin(), types_.begin() + processed);
    }
    if (!liveTypes.empty()) {
        auto retired = [&](uint32_t id) { return !liveTypes[id]; };
        auto prune = [&](auto& index) {
            for (auto& [key, ids] : index) std::erase_if(ids, retired);
        };
        prune(next.names);
        prune(next.pinyin);
        prune(next.extensions);
        prune(next.bigrams);
    }

    {
        std::unique_lock lock(mutex_);
        if (!stillCurrent()) return;
        installSecondaryIndices(std::move(next));
        // New parent paths already have child lists; only their trigrams
        // are missing from the snapshot.
        if (options_.enablePathTrigramIndex) {
            for (uint32_t pi = snapPathPoolSize; pi < pathPool_.entryCount(); ++pi)
                ensurePathTrigramsForPathIdx(pi);
        }

        // Replay records added during Phase 2 build
        uint32_t currentSize = static_cast<uint32_t>(types_.size());
        uint32_t replayCount = processed - snapSize;
        for (uint32_t i = processed; i < currentSize; i++) {
            if (types_[i] == 0) continue;
            if (options_.enablePinyinInitials) {
                while (pinyinInitialsPool_.entryCount() < i) {
                    pinyinInitialsPool_.append("");
                }
                pinyinInitialsPool_.append(me::mandarinInitialsKey(origNamePool_.str(i)));
            }
            // Add trigrams for this record
            addTrigramsForRecord(i, namePool_.data(i), namePool_.length(i));
            addPinyinInitialsForRecord(i);
            addExtensionForRecord(i);
            addCJKBigramsForRecord(i, namePool_.data(i), namePool_.length(i));
            addToRecentCache(i, static_cast<time_t>(modTimes_[i]));
            replayCount++;
        }

        phase2Pending_.store(false, std::memory_order_release);

        LOG_INFO("SearchEngine", "Phase 2 complete: replayed " << replayCount
                 << " mutations, trigram indices active");
    }
}

SearchEngine::V6Snapshot SearchEngine::snapshotForV6() const {
    std::shared_lock lock(mutex_);
    V6Snapshot snap;
    snap.origNamePool = origNamePool_;
    snap.namePool = namePool_;
    snap.pathIndices = pathIndices_;
    snap.pathPool = pathPool_;
    snap.types = types_;
    snap.sizes = sizes_;
    snap.modTimes = modTimes_;
    snap.inodes = inodes_;
    snap.devIds = devIds_;
    snap.birthTimes = birthTimes_;
    snap.accessTimes = accessTimes_;
    snap.liveCount = liveCount_.load(std::memory_order_relaxed);
    return snap;
}
