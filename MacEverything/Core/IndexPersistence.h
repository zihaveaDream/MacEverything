#pragma once
#include "SearchEngine.h"
#include "ContentIndex.h"
#include "ContentIndexPersistence.h"
#include "IndexWAL.h"
#include "PagedIndexWriter.h"
#include "FlatIndexWriter.h"
#include "FileSystemWatcher.h"
#include <string>
#include <memory>
#include <mutex>
#include <atomic>
#include <dispatch/dispatch.h>

/// Orchestrates index persistence: paged base files + WAL + auto-compaction.
class IndexPersistence {
public:
    IndexPersistence(std::shared_ptr<SearchEngine> engine,
                     const std::string& basePath,
                     const std::string& walPath,
                     const std::string& pagesPath,
                     const std::string& ptablePath,
                     const std::string& v6Path);
    ~IndexPersistence();

    IndexPersistence(const IndexPersistence&) = delete;
    IndexPersistence& operator=(const IndexPersistence&) = delete;

    /// Load base index + replay WAL entries.
    /// Tries paged format first, falls back to v3 format, auto-migrates.
    /// Returns the lastEventId from the base file (0 if no file or v1 format).
    uint64_t load();
    uint64_t load(const std::string& expectedConfigSignature);
    bool needsReconciliation() const { return needsReconciliation_.load(); }
    IndexMetadata loadedMetadata() const {
        std::lock_guard<std::recursive_mutex> lock(flushMutex_);
        return lastMetadata_;
    }

    /// Start logging mutations to WAL.
    void attachWAL();

    /// Suppress per-entry stdio flushes during a bounded startup sync. Disabling
    /// the mode flushes and fsyncs pending mutations.
    void setBufferedWALWrites(bool enabled);

    /// Minimum WAL entry count before flush proceeds (unless forced).
    static constexpr uint64_t kCompactThreshold = 100;

    /// Incremental flush: write only dirty pages, swap WAL.
    void flush(uint64_t lastEventId, bool force = false);
    void flush(const IndexMetadata& metadata, bool force = false);

    /// Full compaction: compactRecords() + fullRewrite() + remap ContentIndex.
    /// Called when tombstone ratio > kTombstoneCompactRatio.
    void fullCompact(const IndexMetadata& metadata);

    /// Legacy compact() — delegates to flush() for backward compatibility.
    void compact(uint64_t lastEventId, bool force = false) { flush(lastEventId, force); }
    void compact(const IndexMetadata& metadata, bool force = false) { flush(metadata, force); }

    /// Set the ContentIndex so compaction can propagate index remapping.
    void setContentIndex(std::shared_ptr<ContentIndex> ci) {
        std::lock_guard<std::recursive_mutex> lock(flushMutex_);
        contentIndex_ = std::move(ci);
    }

    /// Set the ContentIndexPersistence so fullCompact can flush content index after remap.
    void setContentIndexPersistence(std::shared_ptr<ContentIndexPersistence> cp) {
        std::lock_guard<std::recursive_mutex> lock(flushMutex_);
        contentPersistence_ = std::move(cp);
    }

    /// Start a GCD timer that flushes with adaptive interval.
    void startAutoCompaction(double intervalSec, std::shared_ptr<FileSystemWatcher> watcher);
    void setMetadataProvider(std::function<IndexMetadata()> provider) {
        std::lock_guard<std::recursive_mutex> lock(flushMutex_);
        metadataProvider_ = std::move(provider);
    }

    /// Stop auto-compaction and wait for in-flight work to finish.
    void stopAutoCompactionAndWait();

    const std::string& basePath() const { return basePath_; }
    const std::string& walPath() const { return walPath_; }
    // Recovery may continue appending to .new until its snapshot can be committed.
    std::string activeWALPath() const {
        std::lock_guard<std::recursive_mutex> lock(flushMutex_);
        return activeWALPath_.empty() ? walPath_ : activeWALPath_;
    }

    // Adaptive interval constants
    static constexpr double kBaseIntervalSec = 300.0;
    static constexpr double kMinIntervalSec  = 30.0;
    static constexpr double kMaxIntervalSec  = 600.0;
    static constexpr size_t kWALSizeFlushThreshold = 2 * 1024 * 1024; // 2MB
    static constexpr double kTombstoneCompactRatio = 0.25;
    static constexpr double kDeadSpaceRewriteRatio = 0.5;

private:
    friend class ServiceEngine; // Serialize content ID publication with compaction.
    std::shared_ptr<SearchEngine> engine_;
    std::shared_ptr<ContentIndex> contentIndex_;
    std::shared_ptr<ContentIndexPersistence> contentPersistence_;
    std::shared_ptr<IndexWAL> wal_;
    std::unique_ptr<PagedIndexWriter> pagedWriter_;
    std::unique_ptr<FlatIndexWriter> flatWriter_;
    std::string basePath_;   // legacy v3 path (index.bin)
    std::string v6Path_;
    std::string walPath_;
    std::string activeWALPath_;
    bool contentRemapPending_ = false;
    dispatch_source_t timer_ = nullptr;
    dispatch_queue_t  timerQueue_ = nullptr;
    double currentIntervalSec_ = 0;
    mutable std::mutex walMutex_;
    std::recursive_mutex timerMutex_;
    std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
    IndexMetadata lastMetadata_;
    std::atomic<bool> needsReconciliation_{false};
    bool recoverySegmentNeeded_ = false;
    bool recoveryBlocked_ = false;
    IndexWAL::ReadState canonicalRead_, recoveryRead_;
    mutable std::recursive_mutex flushMutex_;
    std::function<IndexMetadata()> metadataProvider_;

    friend struct IndexDurability;
    bool flushChecked(const IndexMetadata& metadata, bool force);
    bool fullCompactChecked(const IndexMetadata& metadata);
    bool prepareSnapshotWAL(std::shared_ptr<IndexWAL>& previous);
    bool finishSnapshotWAL(const IndexMetadata& metadata, std::shared_ptr<IndexWAL> previous);

    /// Compute the next auto-compaction interval based on dirty ratio and WAL size.
    double computeAdaptiveInterval() const;

    /// Stop the timer and synchronously wait for any in-flight callback to finish.
    void stopTimer();

    /// Change the fire interval. No-op if the change is < 1 second.
    void rescheduleTimer(double intervalSec);
};
