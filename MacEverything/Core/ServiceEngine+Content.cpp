#include "ServiceEngine.h"
#include "SubtreeRecords.h"
#include "Logger.h"
#include <filesystem>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#include <cstring>
#include <dispatch/dispatch.h>

namespace fs = std::filesystem;

// ═══════════════════════════════════════════════════════
//  Content persistence setup
// ═══════════════════════════════════════════════════════

void ServiceEngine::setupContentPersistence() {
    std::lock_guard commit(contentCommitMutex_);
    const auto settings = configuration();
    if (!settings->contentIndexingEnabled) return;

    auto contentIndex = safeContentIndex();
    auto engine = safeEngine();
    if (!contentIndex || !engine) return;

    std::string cacheDir = settings->cachePath;
    fs::create_directories(cacheDir);

    std::string basePath = cacheDir + "/content_index.bin";
    std::string walPath  = cacheDir + "/content_index.wal";

    auto persistence = safePersistence();
    std::unique_lock<std::recursive_mutex> stable;
    if (persistence) {
        stable = std::unique_lock(persistence->flushMutex_);
        persistence->setContentIndex(contentIndex);
    }
    auto absent = [](const std::string& path) {
        struct stat st {};
        return lstat(path.c_str(), &st) != 0 && errno == ENOENT;
    };
    if (contentIndex->getExtensions().empty() && !contentIndex->indexedFileCount() &&
        !safeContentPersistence() && (!persistence || !persistence->contentRemapPending_) &&
        absent(basePath) && absent(walPath) && absent(walPath + ".new")) {
        if (persistence) persistence->setContentIndexPersistence(nullptr);
        return;
    }

    auto cp = safeContentPersistence();
    if (!cp) {
        cp = std::make_shared<ContentIndexPersistence>(contentIndex, basePath, walPath);
        cp->load();
        cp->attachWAL();
        if (settings->automaticMaintenanceEnabled) cp->startAutoCompaction(300.0);
        setContentPersistence(cp);
    }
    if (persistence) persistence->setContentIndexPersistence(cp);

    // Inspect the existing content IDs only. A former file ID can now be
    // another type or outside the active extension/size/path selection.
    const auto maxSize = contentIndex->getMaxFileSize();
    for (auto id : contentIndex->getIndexedFileIndices()) {
        auto row = engine->getRecord(id);
        if (row.type == 1 && row.size && row.size <= maxSize &&
            contentIndex->hasAllowedExtension(row.name) &&
            settings->allows(SearchEngine::makeFullPath(row.path, row.name), true)) continue;
        contentIndex->removeFile(id);
        cp->walAppendRemove(id);
    }
}

namespace {
bool sameVersion(const struct stat& a, const struct stat& b) {
    return S_ISREG(b.st_mode) && a.st_dev == b.st_dev && a.st_ino == b.st_ino &&
           a.st_size == b.st_size && a.st_mtimespec.tv_sec == b.st_mtimespec.tv_sec &&
           a.st_mtimespec.tv_nsec == b.st_mtimespec.tv_nsec &&
           a.st_ctimespec.tv_sec == b.st_ctimespec.tv_sec &&
           a.st_ctimespec.tv_nsec == b.st_ctimespec.tv_nsec;
}

// A newly encountered file may be a binary with a selected extension.
// Classify it before allocating or reading the tail. Previously indexed
// files usually remain text, so keep a single read for the common case.
struct ContentBytes {
    static constexpr size_t probeSize = 8192;
    char probe[probeSize];
    std::unique_ptr<char[]> large;
    std::string_view text;

    bool load(int fd, size_t size, bool indexed) {
        auto readAll = [fd](char* out, size_t length) {
            while (length) {
                const auto n = read(fd, out, length);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) return false;
                out += n;
                length -= static_cast<size_t>(n);
            }
            return true;
        };
        size_t prefix = 0;
        if (size <= probeSize || !indexed) {
            prefix = std::min(size, probeSize);
            if (!readAll(probe, prefix)) return false;
            if (memchr(probe, 0, prefix)) return true;
            if (prefix == size) {
                text = {probe, size};
                return true;
            }
        }
        large = std::make_unique_for_overwrite<char[]>(size);
        if (prefix) memcpy(large.get(), probe, prefix);
        if (!readAll(large.get() + prefix, size - prefix)) return false;
        if (prefix || !memchr(large.get(), 0, probeSize)) text = {large.get(), size};
        return true;
    }
};
}

// Disk reads, hashing and trigram extraction run outside the mutation queue.
// The shared permit budget covers both startup and live updates.
void ServiceEngine::refreshContentFile(const std::string& path, const std::shared_ptr<SearchEngine>& engine,
                                       const std::shared_ptr<ContentIndex>& index, uint64_t generation) {
    struct Permit {
        std::counting_semaphore<2>& slots;
        ~Permit() { slots.release(); }
    };
    contentReadSlots_.acquire();
    Permit permit{contentReadSlots_};
    if (shuttingDown_ || generation != contentIndexGeneration_ ||
        !isPathAllowedByConfig(path, true)) return;
    const auto [id, expected] = SubtreeRecords::lookup(*engine, path);
    if (id == UINT32_MAX || expected.type != 1 ||
        SearchEngine::makeFullPath(expected.path, expected.name) != path) return;
    uint64_t settingsRevision;
    bool indexed;
    {
        std::shared_lock lock(index->mutex_);
        if (!index->hasAllowedExtensionLocked(expected.name) || expected.size > index->maxFileSize_) return;
        indexed = index->fileInfos_.contains(id);
        settingsRevision = index->settingsGeneration_;
    }
    // Read one descriptor without following a last-component symlink. Compare
    // nanosecond timestamps even when the file index has second precision.
    const int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return;
    struct stat version {}, after {};
    if (fstat(fd, &version) || !S_ISREG(version.st_mode) || version.st_size < 0 ||
        version.st_ino != expected.inode || version.st_mtime != expected.modTime ||
        static_cast<uint64_t>(version.st_size) != expected.size) {
        close(fd);
        return;
    }
    ContentBytes bytes;
    const bool stable = bytes.load(fd, static_cast<size_t>(version.st_size), indexed) &&
                        !fstat(fd, &after) && sameVersion(version, after);
    close(fd);
    if (!stable || shuttingDown_ || generation != contentIndexGeneration_) return;
    const bool text = !bytes.text.empty();
    const auto hash = text ? ContentIndex::hashContent(bytes.text) : 0;
    // The persisted content format has no inode or path. Verify the bytes
    // before reusing an ID, including after same-second writes and compaction.
    auto unchanged = [&] {
        std::shared_lock lock(index->mutex_);
        auto it = index->fileInfos_.find(id);
        if (!text) return it == index->fileInfos_.end();
        return it != index->fileInfos_.end() && it->second.contentHash == hash &&
               it->second.lastModTime == version.st_mtime;
    };
    if (unchanged() && engine->indexForPath(path) == id) return;
    auto trigrams = text ? ContentIndex::extractTrigramsFromView(bytes.text) : std::vector<Trigram>{};
    auto* prepared = &trigrams;
    dispatch_sync(mutationQueue_, ^{
        std::lock_guard commit(this->contentCommitMutex_);
        if (this->shuttingDown_ || generation != this->contentIndexGeneration_ ||
            this->safeEngine() != engine || this->safeContentIndex() != index ||
            !this->isPathAllowedByConfig(path, true)) return;
        auto persistence = this->safePersistence();
        std::unique_lock<std::recursive_mutex> stableIDs;
        if (persistence) stableIDs = std::unique_lock(persistence->flushMutex_);
        auto cp = this->safeContentPersistence();
        struct stat current {};
        if (lstat(path.c_str(), &current) || !sameVersion(version, current)) return;
        // Re-resolve after compaction. Never commit to the pre-read ID.
        const auto [target, row] = SubtreeRecords::lookup(*engine, path);
        if (target == UINT32_MAX) return;
        if (row.type != 1 || row.inode != current.st_ino || row.size != uint64_t(current.st_size) ||
            row.modTime != current.st_mtime || SearchEngine::makeFullPath(row.path, row.name) != path) return;
        {
            std::shared_lock lock(index->mutex_);
            if (index->settingsGeneration_ != settingsRevision) return;
        }
        if (!text) {
            if (index->isFileIndexed(target)) {
                index->removeFile(target);
                if (cp) cp->walAppendRemove(target);
            }
        } else {
            index->insertFileInfo(target, hash, std::move(*prepared), current.st_mtime);
            if (cp) {
                ContentFileInfo info;
                if (index->getFileInfo(target, info))
                    cp->walAppendAdd(target, hash, info.trigrams, current.st_mtime);
            }
        }
    });
}

void ServiceEngine::startContentIndexing() {
    const auto settings = configuration();
    if (!settings->contentIndexingEnabled) return;

    auto engine = safeEngine();
    auto index = safeContentIndex();
    if (!engine || !index || shuttingDown_) return;
    const uint64_t generation = ++contentIndexGeneration_;
    cancelContentIndexing_ = false;
    if (index->getExtensions().empty()) {
        isContentIndexing_ = false;
        if (onContentIndexComplete) onContentIndexComplete(index->indexedFileCount());
        return;
    }
    if (!safeContentPersistence()) setupContentPersistence();
    isContentIndexing_ = true;
    dispatch_group_async(backgroundGroup_, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        auto active = [&] {
            return !this->shuttingDown_ && !this->cancelContentIndexing_ &&
                   this->contentIndexGeneration_ == generation;
        };
        // Enumerate in bounded blocks. Revisit eligible IDs on every launch:
        // content work deferred by a crash has no independent durable cursor.
        uint32_t offset = 0, total;
        uint64_t epoch, loadEpoch;
        {
            std::shared_lock lock(engine->mutex_);
            total = static_cast<uint32_t>(engine->types_.size());
            epoch = engine->compactionGeneration();
            loadEpoch = engine->phase2Epoch_;
        }
        auto limit = index->getMaxFileSize();
        while (offset < total && active()) {
            std::vector<std::string> paths;
            {
                std::shared_lock lock(engine->mutex_);
                if (epoch != engine->compactionGeneration() || loadEpoch != engine->phase2Epoch_) {
                    epoch = engine->compactionGeneration();
                    loadEpoch = engine->phase2Epoch_;
                    offset = 0;
                    total = static_cast<uint32_t>(engine->types_.size());
                }
                const auto end = offset + std::min<uint32_t>(1024, total - offset);
                for (; offset < end; ++offset) {
                    if (engine->types_[offset] != 1 || !engine->sizes_[offset] ||
                        engine->sizes_[offset] > limit) continue;
                    const auto name = engine->origNamePool_.str(offset);
                    if (!index->hasAllowedExtension(name)) continue;
                    // Check the current scope once in refreshContentFile, before
                    // opening the file and outside the file table's read lock.
                    paths.push_back(SearchEngine::makeFullPath(
                        engine->pathPool_.view(engine->pathIndices_[offset]), name));
                }
            }
            auto* batch = &paths;
            const size_t readers = std::min<size_t>(2, paths.size());
            if (readers) dispatch_apply(readers, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^(size_t i) {
                for (; i < batch->size() && active(); i += readers)
                    this->refreshContentFile((*batch)[i], engine, index, generation);
            });
            if (active() && this->onContentIndexProgress) this->onContentIndexProgress(offset, total);
            if (epoch != engine->compactionGeneration()) offset = 0;
        }
        if (generation == this->contentIndexGeneration_) {
            this->isContentIndexing_ = false;
            if (active() && this->onContentIndexComplete)
                this->onContentIndexComplete(index->indexedFileCount());
        }
    });
}

// ═══════════════════════════════════════════════════════
//  Rebuild content index (cancel in-flight, clear, re-index)
// ═══════════════════════════════════════════════════════

void ServiceEngine::rebuildContentIndex() {
    const auto settings = configuration();
    if (!settings->contentIndexingEnabled) return;

    auto engine = safeEngine();
    auto contentIndex = safeContentIndex();
    if (!engine || !contentIndex) return;

    // Invalidate readers without waiting on the queue they commit to.
    std::lock_guard commit(contentCommitMutex_);
    ++contentIndexGeneration_;
    pendingContentPaths_.clear();

    // Stop old content persistence
    {
        auto oldCP = safeContentPersistence();
        if (oldCP) {
            oldCP->stopAutoCompactionAndWait();
        }
        setContentPersistence(nullptr);
    }

    // Replace contentIndex under exclusive lock
    {
        auto exts = contentIndex->getExtensions();
        auto maxSize = contentIndex->getMaxFileSize();

        auto newIndex = std::make_shared<ContentIndex>();
        newIndex->setExtensions(exts);
        newIndex->setMaxFileSize(maxSize);

        std::unique_lock lock(contentMutex_);
        contentIndex_ = newIndex;
    }

    // Re-setup persistence and re-index
    setupContentPersistence();
    startContentIndexing();
}

void ServiceEngine::clearContentIndex() {
    const auto settings = configuration();
    auto contentIndex = safeContentIndex();
    if (!contentIndex) return;

    std::lock_guard commit(contentCommitMutex_);
    ++contentIndexGeneration_;
    pendingContentPaths_.clear();

    std::vector<std::string> exts = contentIndex->getExtensions();
    uint64_t maxSize = contentIndex->getMaxFileSize();

    {
        auto oldCP = safeContentPersistence();
        if (oldCP) {
            oldCP->stopAutoCompactionAndWait();
        }
        setContentPersistence(nullptr);
    }

    std::string cacheDir = settings->cachePath;
    std::error_code ec;
    fs::remove(cacheDir + "/content_index.bin", ec);
    ec.clear();
    fs::remove(cacheDir + "/content_index.wal", ec);
    fs::remove(cacheDir + "/content_index.wal.new", ec);

    auto newIndex = std::make_shared<ContentIndex>();
    newIndex->setExtensions(exts);
    newIndex->setMaxFileSize(maxSize);

    {
        std::unique_lock lock(contentMutex_);
        contentIndex_ = newIndex;
    }

    if (settings->contentIndexingEnabled) {
        setupContentPersistence();
    }

    isContentIndexing_.store(false, std::memory_order_relaxed);
    cancelContentIndexing_.store(false, std::memory_order_relaxed);

    if (onContentIndexComplete) {
        onContentIndexComplete(0);
    }
}

// ═══════════════════════════════════════════════════════
//  Per-file content update (called from FSEvents path)
// ═══════════════════════════════════════════════════════

void ServiceEngine::updateContentForPath(
    const std::string& fullPath, bool removed,
    std::shared_ptr<SearchEngine> engine)
{
    const auto settings = configuration();
    if (!settings->contentIndexingEnabled || shuttingDown_ || !engine) return;
    auto index = safeContentIndex();
    if (!index || (!removed && !index->hasAllowedExtension(fullPath.substr(fullPath.rfind('/') + 1)))) return;
    std::lock_guard commit(contentCommitMutex_);
    if (removed) {
        pendingContentPaths_.erase(fullPath);
        if (!index->indexedFileCount()) return;
        auto persistence = safePersistence();
        std::unique_lock<std::recursive_mutex> stable;
        if (persistence) stable = std::unique_lock(persistence->flushMutex_);
        const auto old = engine->indexForPath(fullPath);
        if (old == UINT32_MAX || !index->isFileIndexed(old)) return;
        index->removeFile(old);
        if (auto cp = safeContentPersistence()) cp->walAppendRemove(old);
        return;
    }
    if (!isPathAllowedByConfig(fullPath, true)) return;
    pendingContentPaths_.insert(fullPath);
    if (contentWorkerRunning_) return;
    contentWorkerRunning_ = true;
    dispatch_group_async(backgroundGroup_, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        for (;;) {
            std::string path;
            uint64_t generation;
            {
                std::lock_guard guard(this->contentCommitMutex_);
                if (this->pendingContentPaths_.empty() || this->shuttingDown_) {
                    this->contentWorkerRunning_ = false;
                    break;
                }
                generation = this->contentIndexGeneration_;
                path = std::move(this->pendingContentPaths_.extract(this->pendingContentPaths_.begin()).value());
            }
            auto current = this->safeEngine();
            auto content = this->safeContentIndex();
            if (!this->safeContentPersistence() && this->safePersistence() &&
                !this->isScanning() && !this->isSyncing()) this->setupContentPersistence();
            if (current && content) this->refreshContentFile(path, current, content, generation);
        }
        if (!this->shuttingDown_ && this->onIndexChanged) this->onIndexChanged();
    });
}
