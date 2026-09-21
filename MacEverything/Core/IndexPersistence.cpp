#include "IndexPersistence.h"
#include "Logger.h"
#include <cerrno>
#include <cstring>
#include <cmath>
#include <cstdio>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#include <cstddef>

namespace {
// A cursor-only checkpoint is valid only for the exact, durable base snapshot.
// Replacing the snapshot invalidates it, including after a crash during compaction.
struct EventCheckpoint {
    uint64_t magic = 0x4D45435030303031ULL;
    uint64_t inode = 0, size = 0;
    int64_t seconds = 0, nanoseconds = 0;
    uint64_t eventID = 0;
    uint32_t crc = 0;
};
bool snapshotIdentity(const std::string& path, EventCheckpoint& value) {
    struct stat st {};
    if (stat(path.c_str(), &st) != 0) return false;
    value.inode = st.st_ino; value.size = st.st_size;
    value.seconds = st.st_mtimespec.tv_sec; value.nanoseconds = st.st_mtimespec.tv_nsec;
    return true;
}
void readCheckpoint(const std::string& path, IndexMetadata& meta) {
    EventCheckpoint saved {}, current {};
    FILE* file = fopen((path + ".checkpoint").c_str(), "rb");
    if (!file) return;
    bool ok = fread(&saved, sizeof(saved), 1, file) == 1;
    fclose(file);
    if (ok && snapshotIdentity(path, current) && saved.magic == current.magic &&
        saved.inode == current.inode && saved.size == current.size &&
        saved.seconds == current.seconds && saved.nanoseconds == current.nanoseconds &&
        saved.crc == IndexWAL::crc32(&saved, offsetof(EventCheckpoint, crc))) {
        meta.lastEventId = saved.eventID;
    }
}
bool writeCheckpoint(const std::string& path, uint64_t eventID) {
    EventCheckpoint value {};
    if (!snapshotIdentity(path, value)) return false;
    value.eventID = eventID;
    value.crc = IndexWAL::crc32(&value, offsetof(EventCheckpoint, crc));
    const std::string temporary = path + ".checkpoint.tmp";
    FILE* file = fopen(temporary.c_str(), "wb");
    if (!file) return false;
    bool ok = fwrite(&value, sizeof(value), 1, file) == 1 && fflush(file) == 0 && fsync(fileno(file)) == 0;
    if (fclose(file) != 0) ok = false;
    if (ok) ok = rename(temporary.c_str(), (path + ".checkpoint").c_str()) == 0;
    if (!ok) unlink(temporary.c_str());
    return ok;
}

bool regularFileExists(const std::string& path) {
    struct stat st {};
    return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

bool syncFile(const std::string& path) {
    const int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) return false;
    const bool ok = fsync(fd) == 0;
    close(fd);
    return ok;
}
} // namespace

IndexPersistence::IndexPersistence(std::shared_ptr<SearchEngine> engine,
                                   const std::string& basePath,
                                   const std::string& walPath,
                                   const std::string& pagesPath,
                                   const std::string& ptablePath,
                                   const std::string& v6Path)
    : engine_(std::move(engine))
    , basePath_(basePath)
    , walPath_(walPath)
    , pagedWriter_(std::make_unique<PagedIndexWriter>(pagesPath, ptablePath))
    , flatWriter_(std::make_unique<FlatIndexWriter>(v6Path))
    , v6Path_(v6Path)
{}

IndexPersistence::~IndexPersistence() {
    alive_->store(false, std::memory_order_release);
    stopTimer();
    if (engine_) engine_->detachWAL();
    {
        std::lock_guard<std::mutex> lock(walMutex_);
        if (wal_) wal_->close();
    }
}

uint64_t IndexPersistence::load() {
    return load("");
}

uint64_t IndexPersistence::load(const std::string& expectedConfigSignature) {
    std::lock_guard<std::recursive_mutex> serialization(flushMutex_);
    needsReconciliation_ = false;
    IndexMetadata meta;
    bool loaded = flatWriter_->exists() && flatWriter_->load(*engine_, &meta);
    if (loaded) readCheckpoint(v6Path_, meta);
    if (!loaded && pagedWriter_->exists()) {
        loaded = pagedWriter_->load(*engine_, &meta);
    }
    if (!loaded) loaded = engine_->loadFromFile(basePath_, &meta.lastEventId);
    if (loaded) {
        lastMetadata_ = meta;
        auto it = meta.extra.find("config_signature");
        const std::string signature = it == meta.extra.end() ? "" : it->second;
        needsReconciliation_ = !expectedConfigSignature.empty() && signature != expectedConfigSignature;
        if (needsReconciliation_) {
            LOG_INFO("IndexPersistence", "Configuration changed — retaining cached records for safe reconciliation");
        }
        if (!flatWriter_->exists()) flatWriter_->fullRewrite(*engine_, meta);
        LOG_INFO("IndexPersistence", "Loaded index, lastEventId=" << meta.lastEventId
                 << ", liveRecords=" << engine_->liveRecordCount());
    }
    // A crash or failed snapshot/rename may leave both segments. The canonical
    // segment is older; replaying .new last restores the latest update/remove.
    for (const auto& path : {walPath_, walPath_ + ".new"}) {
        auto entries = IndexWAL::readAll(path);
        if (!entries.empty()) engine_->replayWALEntries(std::move(entries));
    }
    return needsReconciliation_ ? 0 : meta.lastEventId;
}

void IndexPersistence::attachWAL() {
    std::lock_guard<std::recursive_mutex> serialization(flushMutex_);
    {
        std::lock_guard<std::mutex> lock(walMutex_);
        if (wal_ && wal_->isOpen()) {
            engine_->attachWAL(wal_);
            return;
        }
    }
    // Do not append new operations to the older segment after recovering .new.
    const std::string path = regularFileExists(walPath_ + ".new") ? walPath_ + ".new" : walPath_;
    auto newWal = std::make_shared<IndexWAL>();
    if (newWal->open(path)) {
        {
            std::lock_guard<std::mutex> lock(walMutex_);
            wal_ = newWal;
        }
        activeWALPath_ = path;
        engine_->attachWAL(newWal);
        LOG_INFO("IndexPersistence", "WAL attached at " << path);
    } else {
        LOG_ERROR("IndexPersistence", "Failed to open WAL at " << path);
    }
}

void IndexPersistence::setBufferedWALWrites(bool enabled) {
    std::lock_guard<std::recursive_mutex> serialization(flushMutex_);
    std::shared_ptr<IndexWAL> wal;
    {
        std::lock_guard<std::mutex> lock(walMutex_);
        wal = wal_;
    }
    if (wal) wal->setBufferedWrites(enabled);
}

bool IndexPersistence::prepareSnapshotWAL(std::shared_ptr<IndexWAL>& previous) {
    const std::string nextPath = walPath_ + ".new";
    if (activeWALPath_ == nextPath) {
        // Recovery retries keep appending to the existing live segment. Opening
        // another handle here used to close or reuse the very WAL still in use.
        return true;
    }
    if (regularFileExists(nextPath)) {
        LOG_ERROR("IndexPersistence", "Unrecovered WAL segment exists; deferring rotation: " << nextPath);
        return false;
    }
    auto next = std::make_shared<IndexWAL>();
    if (!next->open(nextPath)) {
        LOG_ERROR("IndexPersistence", "Cannot open replacement WAL: " << nextPath);
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(walMutex_);
        previous = wal_;
        wal_ = next;
    }
    engine_->attachWAL(next);
    activeWALPath_ = nextPath;
    // Every operation before the swap now belongs to the immutable old segment.
    if (previous) previous->sync();
    return true;
}

bool IndexPersistence::finishSnapshotWAL(const IndexMetadata& metadata,
                                        std::shared_ptr<IndexWAL> previous) {
    // fullRewrite uses stdio; explicitly sync the closed snapshot before retiring
    // any recovery log. A failed sync leaves both WAL segments available.
    if (!syncFile(v6Path_) || !syncFile(activeWALPath_)) {
        if (previous) previous->close();
        LOG_ERROR("IndexPersistence", "Snapshot/WAL sync failed; keeping recovery segments");
        return false;
    }
    if (rename(activeWALPath_.c_str(), walPath_.c_str()) != 0) {
        if (previous) previous->close();
        LOG_ERROR("IndexPersistence", "Cannot promote recovery WAL; continuing at " << activeWALPath_);
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(walMutex_);
        if (wal_) wal_->updatePath(walPath_);
    }
    activeWALPath_ = walPath_;
    if (previous) previous->close();
    lastMetadata_ = metadata;
    needsReconciliation_ = false;
    if (contentRemapPending_ && contentPersistence_) contentPersistence_->compact(true);
    contentRemapPending_ = false;
    return true;
}

void IndexPersistence::flush(uint64_t lastEventId, bool force) {
    std::lock_guard<std::recursive_mutex> serialization(flushMutex_);
    IndexMetadata meta = lastMetadata_;
    meta.lastEventId = lastEventId;
    flush(meta, force);
}

void IndexPersistence::flush(const IndexMetadata& metadata, bool force) {
    std::lock_guard<std::recursive_mutex> serialization(flushMutex_);

    static constexpr size_t kWALHeaderSize = 2 * sizeof(uint32_t); // magic + version
    {
        std::lock_guard<std::mutex> lock(walMutex_);
        if (!wal_) {
            LOG_INFO("IndexPersistence", "Skipping flush — no WAL");
            return;
        }
        if (activeWALPath_ != walPath_ + ".new" &&
            wal_->currentSize() <= kWALHeaderSize && flatWriter_->exists() &&
            metadata.extra == lastMetadata_.extra) {
            if (metadata.lastEventId != lastMetadata_.lastEventId) {
                if (writeCheckpoint(v6Path_, metadata.lastEventId)) lastMetadata_ = metadata;
            }
            return;
        }
        if (!force && activeWALPath_ != walPath_ + ".new") {
            if (!wal_->isDirty()) {
                LOG_INFO("IndexPersistence", "Skipping flush — no mutations since last flush");
                return;
            }
            if (wal_->entryCount() < kCompactThreshold) {
                LOG_INFO("IndexPersistence", "Skipping flush — only "
                          << wal_->entryCount() << " entries (threshold=" << kCompactThreshold << ")");
                return;
            }
        }
    }

    // Check if full compaction is needed (tombstone ratio)
    uint32_t totalCount = engine_->recordCount();
    uint32_t liveCount = engine_->liveRecordCount();
    double tombstoneRatio = totalCount > 0
        ? static_cast<double>(totalCount - liveCount) / totalCount
        : 0.0;

    if (tombstoneRatio > kTombstoneCompactRatio) {
        LOG_INFO("IndexPersistence", "Tombstone ratio " << (tombstoneRatio * 100)
                  << "% > " << (kTombstoneCompactRatio * 100) << "% — triggering full compaction");
        fullCompact(metadata);
        return;
    }

    std::shared_ptr<IndexWAL> previous;
    if (!prepareSnapshotWAL(previous)) return;
    if (!flatWriter_->fullRewrite(*engine_, metadata)) {
        if (previous) previous->close();
        LOG_ERROR("IndexPersistence", "Snapshot failed; retaining canonical and .new WAL for recovery");
        return;
    }
    if (finishSnapshotWAL(metadata, previous)) {
        LOG_INFO("IndexPersistence", "Flushed v6 index, lastEventId=" << metadata.lastEventId);
    }
}

void IndexPersistence::fullCompact(const IndexMetadata& metadata) {
    std::lock_guard<std::recursive_mutex> serialization(flushMutex_);
    std::shared_ptr<IndexWAL> previous;
    if (!prepareSnapshotWAL(previous)) return;

    // 3. Compact in-memory records (remove tombstones)
    uint32_t beforeTotal = engine_->recordCount();
    uint32_t beforeLive = engine_->liveRecordCount();
    auto remap = engine_->compactRecords();
    uint32_t reclaimed = beforeTotal - beforeLive;
    if (reclaimed > 0) {
        LOG_INFO("IndexPersistence", "Reclaimed " << reclaimed << " tombstones ("
                  << beforeTotal << " -> " << beforeLive << " records)");
    }
    if (!remap.empty() && contentIndex_) {
        contentIndex_->remapFileIndices(remap);
        // Persist this remapping only after the matching file snapshot succeeds.
        contentRemapPending_ = true;
    }

    if (!flatWriter_->fullRewrite(*engine_, metadata)) {
        if (previous) previous->close();
        LOG_ERROR("IndexPersistence", "Compaction snapshot failed; retaining both recovery WAL segments");
        return;
    }
    if (finishSnapshotWAL(metadata, previous)) {
        LOG_INFO("IndexPersistence", "Full compaction done, lastEventId=" << metadata.lastEventId);
    }
}

double IndexPersistence::computeAdaptiveInterval() const {
    auto dirtyPages = engine_->getDirtyPageNumbers();
    uint32_t dirtyCount = static_cast<uint32_t>(dirtyPages.size());
    uint32_t liveCount = engine_->liveRecordCount();
    uint32_t totalPages = (liveCount + SearchEngine::kRecordsPerPage - 1) / SearchEngine::kRecordsPerPage;
    if (totalPages == 0) totalPages = 1;

    double dirtyRatio = static_cast<double>(dirtyCount) / totalPages;

    double interval;
    if (dirtyRatio > 0.3) {
        interval = kMinIntervalSec;
    } else if (dirtyRatio > 0.1) {
        interval = kBaseIntervalSec * 0.5;
    } else if (dirtyRatio > 0.01) {
        interval = kBaseIntervalSec;
    } else {
        interval = kMaxIntervalSec;
    }

    // WAL size override
    size_t walSize = 0;
    {
        std::lock_guard<std::mutex> lock(walMutex_);
        if (wal_) walSize = wal_->currentSize();
    }
    if (walSize > kWALSizeFlushThreshold) {
        interval = std::min(interval, kMinIntervalSec);
    }

    return interval;
}

void IndexPersistence::stopTimer() {
    if (timer_) {
        dispatch_source_cancel(timer_);
        dispatch_release(timer_);
        timer_ = nullptr;
    }
    if (timerQueue_) {
        dispatch_sync(timerQueue_, ^{});
        dispatch_release(timerQueue_);
        timerQueue_ = nullptr;
    }
    currentIntervalSec_ = 0;
}

void IndexPersistence::rescheduleTimer(double intervalSec) {
    if (!timer_) return;
    if (std::abs(intervalSec - currentIntervalSec_) < 1.0) return;

    uint64_t intervalNs = static_cast<uint64_t>(intervalSec * NSEC_PER_SEC);
    dispatch_source_set_timer(timer_,
                              dispatch_time(DISPATCH_TIME_NOW, intervalNs),
                              intervalNs,
                              30 * NSEC_PER_SEC);
    currentIntervalSec_ = intervalSec;
}

void IndexPersistence::startAutoCompaction(double intervalSec, std::shared_ptr<FileSystemWatcher> watcher) {
    stopTimer();
    alive_ = std::make_shared<std::atomic<bool>>(true);

    currentIntervalSec_ = intervalSec;
    timerQueue_ = dispatch_queue_create("com.maceverything.index.compaction", DISPATCH_QUEUE_SERIAL);
    timer_ = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, timerQueue_);

    uint64_t intervalNs = static_cast<uint64_t>(intervalSec * NSEC_PER_SEC);
    dispatch_source_set_timer(timer_,
                              dispatch_time(DISPATCH_TIME_NOW, intervalNs),
                              intervalNs,
                              30 * NSEC_PER_SEC);

    auto* self = this;
    auto alive = alive_;
    dispatch_source_set_event_handler(timer_, ^{
        if (!alive->load(std::memory_order_acquire)) return;
        uint64_t eventId = watcher ? watcher->getLastEventId() : 0;
        std::function<IndexMetadata()> provider;
        {
            std::lock_guard<std::recursive_mutex> lock(self->flushMutex_);
            provider = self->metadataProvider_;
        }
        if (provider) self->flush(provider());
        else self->flush(eventId);
        double newInterval = self->computeAdaptiveInterval();
        self->rescheduleTimer(newInterval);
    });

    dispatch_resume(timer_);
    LOG_INFO("IndexPersistence", "Auto-compaction started (initial interval " << intervalSec << "s)");
}

void IndexPersistence::stopAutoCompactionAndWait() {
    stopTimer();
}
