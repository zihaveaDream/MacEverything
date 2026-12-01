#include "ServiceEngine.h"
#include "DirectoryScanner.h"
#include "RescanDebounce.h"
#include "Logger.h"
#include <sys/stat.h>
#include <cerrno>

namespace {
bool containsPath(const std::string& parent, const std::string& child) {
    if (parent == "/") return !child.empty() && child.front() == '/';
    return child == parent || (child.size() > parent.size() &&
        child.compare(0, parent.size(), parent) == 0 && child[parent.size()] == '/');
}
bool sameRecord(const FileRecord& a, const FileRecord& b) {
    // atime may change simply because a file was read, while st_dev may change
    // across mount sessions. Treat neither as content/index identity.
    return a.name == b.name && a.path == b.path && a.type == b.type && a.size == b.size &&
        a.modTime == b.modTime && a.birthTime == b.birthTime && a.inode == b.inode;
}
}

bool ServiceEngine::applyFSEvents(const std::vector<FileSystemWatcher::Event>& events,
                                  std::shared_ptr<SearchEngine> engine,
                                  bool deferRescans,
                                  std::vector<std::string>* deferredRescanPaths) {
    if (shuttingDown_.load(std::memory_order_acquire)) return false;
    std::vector<SearchEngine::MutationOp> operations;
    std::vector<std::string> rescanRoots;
    std::vector<std::string> removedDirectories;
    std::vector<std::pair<std::string, bool>> contentUpdates;
    bool complete = true;
    const auto previousRetries = retryPaths();
    auto roots = effectiveScanRoots();
    // Check roots once per batch. ENOENT under a disconnected mount is not a deletion.
    bool rootsAvailable = true;
    for (const auto& root : roots) {
        struct stat st;
        if (stat(root.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) rootsAvailable = false;
    }
    constexpr FSEventStreamEventFlags reconcileFlags =
        kFSEventStreamEventFlagMustScanSubDirs | kFSEventStreamEventFlagUserDropped |
        kFSEventStreamEventFlagKernelDropped | kFSEventStreamEventFlagEventIdsWrapped |
        kFSEventStreamEventFlagRootChanged;
    for (const auto& event : events) {
        if (event.path.empty()) continue; // checkpoint-only batch marker
        const auto& path = event.path;
        if (event.flags & kFSEventStreamEventFlagUnmount) {
            if (isPathAllowedByConfig(path, false)) { rememberRetryPaths({path}); complete = false; }
            continue;
        }
        if (event.flags & reconcileFlags) {
            bool relevant = false;
            for (const auto& root : roots) {
                if (containsPath(path, root)) { rescanRoots.push_back(root); relevant = true; }
            }
            if (!relevant && isPathAllowedByConfig(path, false)) rescanRoots.push_back(path);
            continue;
        }
        if (!isPathAllowedByConfig(path, false)) continue;
        if (!config_.includeAppBundleContents && isInsideAppBundle(path)) continue;
        struct stat st;
        const bool exists = lstat(path.c_str(), &st) == 0;
        const int statError = exists ? 0 : errno;
        if (!exists) {
            if (!rootsAvailable || (statError != ENOENT && statError != ENOTDIR)) {
                const auto slash = path.rfind('/');
                rememberRetryPaths({slash == 0 ? "/" : path.substr(0, slash)});
                complete = false;
                continue;
            }
            if (event.flags & kFSEventStreamEventFlagItemIsDir) removedDirectories.push_back(path);
            operations.push_back({SearchEngine::MutationOp::REMOVE, path, {}});
            if (config_.contentIndexingEnabled) contentUpdates.push_back({path, true});
            continue;
        }
        const size_t slash = path.rfind('/');
        const std::string name = path.substr(slash == std::string::npos ? 0 : slash + 1);
        if (name.empty()) continue;
        FileRecord record;
        record.name = name;
        record.path = slash == 0 ? "/" : path.substr(0, slash);
        record.type = S_ISREG(st.st_mode) ? 1 : S_ISDIR(st.st_mode) ? (pathEndsWithApp(path) ? 5 : 2)
                    : S_ISLNK(st.st_mode) ? 3 : 4;
        record.size = S_ISREG(st.st_mode) ? static_cast<uint64_t>(st.st_size) : 0;
        record.modTime = st.st_mtime; record.birthTime = st.st_birthtime; record.accessTime = st.st_atime;
        record.inode = st.st_ino; record.devId = static_cast<int32_t>(st.st_dev);
        const auto oldIndex = engine->indexForPath(path);
        const bool newOrChanged = oldIndex == UINT32_MAX || !sameRecord(engine->getRecord(oldIndex), record);
        if (newOrChanged) operations.push_back({SearchEngine::MutationOp::UPDATE, path, record});
        // A moved-in directory may have no individual events for its descendants.
        if ((record.type == 2 || (record.type == 5 && config_.includeAppBundleContents)) &&
            (event.flags & (kFSEventStreamEventFlagItemCreated | kFSEventStreamEventFlagItemRenamed))) {
            rescanRoots.push_back(path);
        }
        if (newOrChanged && record.type == 1 && config_.contentIndexingEnabled && isPathAllowedByConfig(path, true))
            contentUpdates.push_back({path, false});
    }
    engine->batchMutate(std::move(operations));
    for (const auto& path : minimizeRescanPaths(removedDirectories)) engine->removeByPathPrefix(path);
    const auto minimizedRescans = minimizeRescanPaths(std::move(rescanRoots));
    if (deferRescans) {
        if (deferredRescanPaths) {
            deferredRescanPaths->insert(deferredRescanPaths->end(), minimizedRescans.begin(), minimizedRescans.end());
        }
    } else {
        for (const auto& path : minimizedRescans) {
            if (!reconcileRoots({path}, engine)) complete = false;
        }
    }
    for (const auto& update : contentUpdates) updateContentForPath(update.first, update.second, engine);
    if (!complete) LOG_INFO("FSWatcher", "Unreadable paths retained for scoped retry");
    if (!deferRescans && retryPaths() != previousRetries) {
        // Persist unfinished work before allowing the batch cursor to advance.
        auto persistence = safePersistence();
        if (persistence) persistence->flush(buildMetadata(), true);
    }
    return !shuttingDown_.load(std::memory_order_acquire);
}

void ServiceEngine::startMonitoring(uint64_t sinceEventId) {
    if (shuttingDown_.load(std::memory_order_acquire) || isMonitoring_.load()) return;
    std::vector<std::string> exclusions = scanConfig().excludedPaths;
    exclusions.insert(exclusions.end(), config_.hardExcludedPaths.begin(), config_.hardExcludedPaths.end());
    if (!config_.cachePath.empty()) exclusions.push_back(config_.cachePath);
    watcher_->setExclusionPaths(std::move(exclusions));
    if (sinceEventId == 0) sinceEventId = safeEventId_.load(std::memory_order_acquire);
    if (sinceEventId == 0) sinceEventId = FileSystemWatcher::getCurrentSystemEventId();
    watcher_->acknowledgeEventId(safeEventId_.load(std::memory_order_acquire));
    watcher_->start(effectiveScanRoots(), sinceEventId, [this](std::vector<FileSystemWatcher::Event> events) {
        if (this->shuttingDown_.load(std::memory_order_acquire)) return;
        dispatch_sync(this->mutationQueue_, ^{
            auto engine = this->safeEngine();
            if (!engine || !this->applyFSEvents(events, engine)) return;
            if (!this->checkpointBlocked_.load(std::memory_order_acquire)) {
                uint64_t cursor = 0;
                for (const auto& event : events) cursor = std::max(cursor, event.eventId);
                this->safeEventId_.store(cursor, std::memory_order_release);
                this->watcher_->acknowledgeEventId(cursor);
            }
            if (this->onIndexChanged) this->onIndexChanged();
        });
    });
    // The stream's start position may exceed the durable checkpoint after a partial
    // scan. Persistence uses the ServiceEngine watermark in that case.
    isMonitoring_.store(watcher_->isRunning(), std::memory_order_relaxed);
}

void ServiceEngine::stopMonitoring() {
    watcher_->stop();

    {
        std::lock_guard<std::mutex> lock(pendingRescanMutex_);
        if (rescanDebounceTimer_) {
            dispatch_source_cancel(rescanDebounceTimer_);
            dispatch_release(rescanDebounceTimer_);
            rescanDebounceTimer_ = nullptr;
        }
        pendingRescanPaths_.clear();
        lastRescanTime_.clear();
    }

    auto persistence = safePersistence();
    if (persistence) {
        persistence->stopAutoCompactionAndWait();
    }
    auto cp = safeContentPersistence();
    if (cp) {
        cp->stopAutoCompactionAndWait();
    }
    isMonitoring_.store(false, std::memory_order_relaxed);
}

// ═══════════════════════════════════════════════════════
//  Rescan debounce
// ═══════════════════════════════════════════════════════

void ServiceEngine::scheduleRescanForPaths(const std::vector<std::string>& paths) {
    if (shuttingDown_.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> lock(pendingRescanMutex_);

    pendingRescanPaths_ = mergeRescanPaths(pendingRescanPaths_, minimizeRescanPaths(paths));

    LOG_INFO("FSWatcher", "Debounce: " << pendingRescanPaths_.size()
             << " pending rescan path(s), scheduling " << kRescanDebounceDelaySec << "s delay");

    if (rescanDebounceTimer_) {
        dispatch_source_cancel(rescanDebounceTimer_);
        dispatch_release(rescanDebounceTimer_);
        rescanDebounceTimer_ = nullptr;
    }

    rescanDebounceTimer_ = dispatch_source_create(
        DISPATCH_SOURCE_TYPE_TIMER, 0, 0, mutationQueue_);

    uint64_t delaySec = static_cast<uint64_t>(kRescanDebounceDelaySec * NSEC_PER_SEC);
    dispatch_source_set_timer(rescanDebounceTimer_, dispatch_time(DISPATCH_TIME_NOW, delaySec),
                              DISPATCH_TIME_FOREVER, NSEC_PER_SEC / 10);

    dispatch_source_set_event_handler(rescanDebounceTimer_, ^{
        this->flushPendingRescans();
    });
    dispatch_resume(rescanDebounceTimer_);
}

void ServiceEngine::flushPendingRescans() {
    if (shuttingDown_.load(std::memory_order_acquire)) return;
    std::set<std::string> pathsToRescan;
    std::set<std::string> throttledPaths;
    {
        std::lock_guard<std::mutex> lock(pendingRescanMutex_);
        for (const auto& path : pendingRescanPaths_) {
            if (shouldThrottleRescan(path, lastRescanTime_, kRescanThrottleIntervalSec)) {
                throttledPaths.insert(path);
                LOG_INFO("FSWatcher", "Throttled rescan for: " << path
                         << " (within " << kRescanThrottleIntervalSec << "s window)");
            } else {
                pathsToRescan.insert(path);
            }
        }
        pendingRescanPaths_ = throttledPaths;

        if (rescanDebounceTimer_) {
            dispatch_source_cancel(rescanDebounceTimer_);
            dispatch_release(rescanDebounceTimer_);
            rescanDebounceTimer_ = nullptr;
        }
    }

    if (pathsToRescan.empty() && throttledPaths.empty()) return;

    LOG_INFO("FSWatcher", "Flushing debounced rescan: " << pathsToRescan.size()
             << " path(s) to rescan, " << throttledPaths.size() << " throttled");

    for (const auto& path : pathsToRescan) {
        rescanSubtree(path);

        std::lock_guard<std::mutex> lock(pendingRescanMutex_);
        lastRescanTime_[path] = std::chrono::steady_clock::now();
    }

    // Clean up old entries in lastRescanTime_ (> 2x throttle interval)
    {
        std::lock_guard<std::mutex> lock(pendingRescanMutex_);
        auto now = std::chrono::steady_clock::now();
        for (auto it = lastRescanTime_.begin(); it != lastRescanTime_.end(); ) {
            auto elapsed = std::chrono::duration<double>(now - it->second).count();
            if (elapsed > kRescanThrottleIntervalSec * 2.0) {
                it = lastRescanTime_.erase(it);
            } else {
                ++it;
            }
        }
    }

    // If there are throttled paths, schedule a retry when throttle expires
    if (!throttledPaths.empty()) {
        std::lock_guard<std::mutex> lock(pendingRescanMutex_);
        if (!rescanDebounceTimer_) {
            rescanDebounceTimer_ = dispatch_source_create(
                DISPATCH_SOURCE_TYPE_TIMER, 0, 0, mutationQueue_);
            uint64_t delay = static_cast<uint64_t>(kRescanThrottleIntervalSec * NSEC_PER_SEC);
            dispatch_source_set_timer(rescanDebounceTimer_,
                                      dispatch_time(DISPATCH_TIME_NOW, delay),
                                      DISPATCH_TIME_FOREVER, NSEC_PER_SEC);
            dispatch_source_set_event_handler(rescanDebounceTimer_, ^{
                this->flushPendingRescans();
            });
            dispatch_resume(rescanDebounceTimer_);
        }
    }
}

void ServiceEngine::rescanSubtree(const std::string& dir) {
    if (shuttingDown_.load(std::memory_order_acquire) || dir.empty() ||
        !isPathAllowedByConfig(dir, false)) return;
    auto engine = safeEngine();
    if (!engine) return;
    dispatch_group_async(backgroundGroup_, mutationQueue_, ^{
        if (this->shuttingDown_.load(std::memory_order_acquire)) return;
        this->reconcileRoots({dir}, engine);
        auto persistence = this->safePersistence();
        if (persistence) persistence->flush(this->buildMetadata(), true);
        if (this->onIndexChanged) this->onIndexChanged();
    });
}
