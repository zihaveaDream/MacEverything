#include "IndexDurability.h"
#include "CollectorMetrics.h"
#include "ServiceEngine.h"
#include "DirectoryScanner.h"
#include "RescanDebounce.h"
#include "Logger.h"
#include "EventTrace.h"
#include "SubtreeRecords.h"
#include <filesystem>
#include <string_view>
#include <unordered_map>
#include <sys/stat.h>
#include <sys/attr.h>
#include <sys/param.h>
#include <cerrno>

namespace {
bool containsPath(const std::string& parent, const std::string& child) {
    if (parent == "/") return !child.empty() && child.front() == '/';
    return child == parent || (child.size() > parent.size() &&
        child.compare(0, parent.size(), parent) == 0 && child[parent.size()] == '/');
}
// On a case-insensitive volume, lstat of the old spelling may still
// succeed after a rename. Defer the stale alias to its parent's enumeration.
bool hasDifferentName(const std::string& path, std::string_view requested) {
    struct attrlist attrs {};
    attrs.bitmapcount = ATTR_BIT_MAP_COUNT;
    attrs.commonattr = ATTR_CMN_NAME;
    struct NameResult {
        uint32_t length;
        attrreference_t ref;
        char bytes[NAME_MAX + 1];
    } result {};
    if (getattrlist(path.c_str(), &attrs, &result, sizeof(result), FSOPT_NOFOLLOW) != 0 ||
        result.ref.attr_length < 2 || result.ref.attr_length > sizeof(result.bytes) ||
        result.ref.attr_dataoffset != sizeof(attrreference_t)) return false;
    return std::string_view(result.bytes, result.ref.attr_length - 1) != requested;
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
    const auto settings = configuration();
    ME_COUNT(event_batches, 1);
    ME_COUNT(events, events.size());
    if (shuttingDown_.load(std::memory_order_acquire)) return false;
    if (events.empty() || (events.size() == 1 && events.front().path.empty() && !events.front().flags))
        return true; // A marker still advances the watermark in the caller.
    std::vector<SearchEngine::MutationOp> operations;
    std::vector<std::string> rescanRoots;
    std::vector<std::string> removedDirectories;
    std::vector<std::string> contentRemovals;
    std::vector<std::string> contentUpdates;
    std::vector<std::string> retries;
    const auto previousRetries = retryPaths();
    const auto& roots = settings->roots;
    std::vector<InodeKey> identities;
    identities.reserve(roots.size());
    for (const auto& root : roots) {
        struct stat st {};
        if (stat(root.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
            retries.push_back(root);
            identities.push_back({});
        } else {
            identities.push_back({st.st_dev, st.st_ino});
        }
    }

    constexpr FSEventStreamEventFlags reconcileFlags =
        kFSEventStreamEventFlagMustScanSubDirs | kFSEventStreamEventFlagUserDropped |
        kFSEventStreamEventFlagKernelDropped | kFSEventStreamEventFlagEventIdsWrapped |
        kFSEventStreamEventFlagRootChanged;
    // Views refer to the unmodified callback vector. Preserve first-seen order
    // and combine flags only inside one uninterrupted ordinary-event interval.
    struct Pending { const std::string* path; FSEventStreamEventFlags flags; };
    std::vector<Pending> pending;
    std::unordered_map<std::string_view, size_t> positions;
    pending.reserve(events.size());
    positions.reserve(events.size());
    for (const auto& event : events) {
        const auto& path = event.path;
        if (path.empty() || event.flags & (reconcileFlags | kFSEventStreamEventFlagUnmount |
                                           kFSEventStreamEventFlagMount | kFSEventStreamEventFlagHistoryDone)) {
            positions.clear();
            const bool unmounted = event.flags & kFSEventStreamEventFlagUnmount;
            if (!(event.flags & (reconcileFlags | kFSEventStreamEventFlagMount)) && !unmounted)
                continue; // HistoryDone or a checkpoint-only marker.
            auto& repairs = unmounted ? retries : rescanRoots;
            constexpr auto lostHistory = kFSEventStreamEventFlagUserDropped |
                kFSEventStreamEventFlagKernelDropped | kFSEventStreamEventFlagEventIdsWrapped;
            const bool global = (event.flags & lostHistory) != 0;
            bool relevant = false;
            for (const auto& root : roots) {
                if (global || path.empty() || containsPath(path, root)) {
                    repairs.push_back(root);
                    relevant = true;
                }
            }
            if (!relevant && settings->allows(path, false)) {
                if (!unmounted && !settings->includeAppBundleContents && pathEndsWithApp(path))
                    repairs.push_back(std::filesystem::path(path).parent_path().string());
                else
                    repairs.push_back(path);
            }
            continue;
        }
        auto [it, inserted] = positions.emplace(path, pending.size());
        if (inserted) pending.push_back({&path, event.flags});
        else pending[it->second].flags |= event.flags;
    }

    // Never interpret ENOENT from a disappearing mount as a deletion, even
    // when the unmount marker followed that path in the same callback.
    const auto unavailable = minimizeRescanPaths(retries);
    auto intersectsUnavailable = [&](const std::string& path) {
        return std::any_of(unavailable.begin(), unavailable.end(), [&](const std::string& blocked) {
            return containsPath(blocked, path) || containsPath(path, blocked);
        });
    };
    for (const auto& event : pending) {
        const auto& path = *event.path;
        if (intersectsUnavailable(path)) continue;
        if (!settings->allows(path, false)) continue;
        struct stat st;
        const bool exists = lstat(path.c_str(), &st) == 0;
        const int statError = exists ? 0 : errno;
        if (!exists) {
            if (statError != ENOENT && statError != ENOTDIR) {
                const auto slash = path.rfind('/');
                retries.push_back(slash == 0 ? "/" : path.substr(0, slash));
                continue;
            }
            if (event.flags & kFSEventStreamEventFlagItemIsDir) {
                removedDirectories.push_back(path);
            } else {
                const auto [id, old] = SubtreeRecords::lookup(*engine, path);
                if (id == UINT32_MAX) continue;
                if (SearchEngine::makeFullPath(old.path, old.name) != path) continue;
                if (old.type == 2 || old.type == 5) removedDirectories.push_back(path);
                else {
                    operations.push_back({SearchEngine::MutationOp::REMOVE, path, {}});
                    if (settings->contentIndexingEnabled) contentRemovals.push_back(path);
                }
            }
            continue;
        }
        const size_t slash = path.rfind('/');
        const std::string name = path.substr(slash == std::string::npos ? 0 : slash + 1);
        if (name.empty()) continue;
        FileRecord record;
        record.name = name;
        record.path = slash == 0 ? "/" : path.substr(0, slash);
        if ((event.flags & kFSEventStreamEventFlagItemRenamed) && hasDifferentName(path, record.name) &&
            settings->allows(record.path, false)) {
            rescanRoots.push_back(record.path);
            continue;
        }
        record.type = S_ISREG(st.st_mode) ? 1 : S_ISDIR(st.st_mode) ? (pathEndsWithApp(path) ? 5 : 2)
                    : S_ISLNK(st.st_mode) ? 3 : 4;
        record.size = S_ISREG(st.st_mode) ? static_cast<uint64_t>(st.st_size) : 0;
        record.modTime = st.st_mtime; record.birthTime = st.st_birthtime; record.accessTime = st.st_atime;
        record.inode = st.st_ino; record.devId = static_cast<int32_t>(st.st_dev);
        const auto [oldIndex, old] = SubtreeRecords::lookup(*engine, path);
        const bool newOrChanged = oldIndex == UINT32_MAX || !sameRecord(old, record);
        if (newOrChanged) {
            if ((old.type == 2 || old.type == 5) && record.type != 2 && record.type != 5)
                removedDirectories.push_back(SearchEngine::makeFullPath(old.path, old.name));
            operations.push_back({SearchEngine::MutationOp::UPDATE, path, record});
        }
        // A moved-in directory may have no individual events for its descendants.
        if ((record.type == 2 || (record.type == 5 && settings->includeAppBundleContents)) &&
            (event.flags & (kFSEventStreamEventFlagItemCreated | kFSEventStreamEventFlagItemRenamed))) {
            const bool changedSpelling = (old.type == 2 || old.type == 5) && old.name != name;
            rescanRoots.push_back(changedSpelling && settings->allows(record.path, false)
                                      ? record.path : path);
        }
        if (settings->contentIndexingEnabled &&
            (newOrChanged || (event.flags & kFSEventStreamEventFlagItemModified))) {
            if (old.type == 1) contentRemovals.push_back(path);
            if (record.type == 1 && settings->allows(path, true)) contentUpdates.push_back(path);
        }
    }

    // Revalidate devices before committing anything based on lstat. If a
    // root switched identity, the collected diff is no longer a unit.
    for (size_t i = 0; i < roots.size(); ++i) {
        if (identities[i].ino == 0) continue;
        struct stat current {};
        if (stat(roots[i].c_str(), &current) != 0 || current.st_dev != identities[i].dev ||
            current.st_ino != identities[i].ino) {
            retries = roots;
            operations.clear();
            removedDirectories.clear();
            rescanRoots.clear();
            contentRemovals.clear();
            contentUpdates.clear();
            break;
        }
    }
    // Invalidate content while its old record ID is still resolvable. Apply
    // removals before upserts, so a case-only replacement remains searchable.
    for (const auto& path : contentRemovals) updateContentForPath(path, true, engine);
    for (const auto& path : minimizeRescanPaths(std::move(removedDirectories))) {
        auto content = settings->contentIndexingEnabled ? safeContentIndex() : nullptr;
        if (content && content->indexedFileCount()) {
            // A concurrent remap invalidates the old ID. Repeat the visit
            // before the directory is removed, resolving each path anew.
            while (!SubtreeRecords::visit(*engine, {path}, [&](uint32_t id, const FileRecord& record) {
                if (record.type == 1 && content->isFileIndexed(id))
                    updateContentForPath(SearchEngine::makeFullPath(record.path, record.name), true, engine);
                return !shuttingDown_.load(std::memory_order_acquire);
            })) {
                if (shuttingDown_.load(std::memory_order_acquire)) return false;
            }
        }
        if (auto store = safePersistence()) {
            if (!IndexDurability::removeDirectory(*store, path)) {
                checkpointBlocked_.store(true, std::memory_order_release);
                retries.push_back(std::filesystem::path(path).parent_path().string());
            }
        } else {
            SubtreeRecords::removeExact(*engine, path);
        }
    }
    std::stable_partition(operations.begin(), operations.end(), [](const auto& op) {
        return op.type == SearchEngine::MutationOp::REMOVE;
    });
    engine->batchMutate(std::move(operations));
    auto minimizedRescans = minimizeRescanPaths(std::move(rescanRoots));
    std::erase_if(minimizedRescans, [&](const auto& path) {
        if (!intersectsUnavailable(path)) return false;
        retries.push_back(path);
        return true;
    });
    bool complete = retries.empty();
    if (deferRescans) {
        if (deferredRescanPaths) {
            deferredRescanPaths->insert(deferredRescanPaths->end(), minimizedRescans.begin(), minimizedRescans.end());
        }
    } else if (!minimizedRescans.empty()) {
        if (!reconcileRoots(minimizedRescans, engine)) complete = false;
    }
    if (!retries.empty()) rememberRetryPaths(retries);
    for (const auto& path : contentUpdates) updateContentForPath(path, false, engine);
    if (!complete) LOG_INFO("FSWatcher", "Unreadable paths retained for scoped retry");
    if (auto store = safePersistence()) {
        // A change to the retry set must be durable before the watermark.
        // Ordinary live updates keep the old disk cursor until a checkpoint.
        const bool saved = !deferRescans && retryPaths() != previousRetries
            ? IndexDurability::commit(*store, buildMetadata())
            : IndexDurability::flushIfLarge(*store, store->loadedMetadata());
        if (!saved) {
            checkpointBlocked_.store(true, std::memory_order_release);
            rememberRetryPaths(roots);
            LOG_ERROR("FSWatcher", "WAL or retry checkpoint failed; retaining prior cursor");
            if (deferRescans) return false;
        }
    }
    return !shuttingDown_.load(std::memory_order_acquire);
}

void ServiceEngine::startMonitoring(uint64_t sinceEventId) {
    const auto settings = configuration();
    if (!settings->realtimeMonitoring || shuttingDown_.load(std::memory_order_acquire) ||
        isMonitoring_.load()) return;
    std::vector<std::string> exclusions = settings->exclusions;
    exclusions.insert(exclusions.end(), settings->hardExcludedPaths.begin(), settings->hardExcludedPaths.end());
    if (!settings->cachePath.empty()) exclusions.push_back(settings->cachePath);
    watcher_->setExclusionPaths(std::move(exclusions));
    if (sinceEventId == 0) sinceEventId = safeEventId_.load(std::memory_order_acquire);
    if (sinceEventId == 0) sinceEventId = FileSystemWatcher::getCurrentSystemEventId();
    watcher_->acknowledgeEventId(safeEventId_.load(std::memory_order_acquire));
    watcher_->start(settings->roots, sinceEventId, [this](std::vector<FileSystemWatcher::Event> events) {
        if (this->shuttingDown_.load(std::memory_order_acquire)) return;
        // dispatch_sync keeps the callback vector alive. Capture a pointer
        // rather than copying every event and path into the block.
        const auto* batch = &events;
#ifdef ME_EVENT_TRACE
        const auto received = me::eventTrace::callbackStart;
        const auto queued = me::eventTrace::now();
#endif
        dispatch_sync(this->mutationQueue_, ^{
#ifdef ME_EVENT_TRACE
            const auto started = me::eventTrace::now();
#endif
            auto engine = this->safeEngine();
            if (!engine || !this->applyFSEvents(*batch, engine)) return;
#ifdef ME_EVENT_TRACE
            const auto applied = me::eventTrace::now();
#endif
            if (!this->checkpointBlocked_.load(std::memory_order_acquire)) {
                uint64_t cursor = 0;
                bool wrapped = false;
                for (const auto& event : *batch) {
                    if (event.flags & kFSEventStreamEventFlagEventIdsWrapped) {
                        wrapped = true;
                        cursor = 0;
                    }
                    cursor = std::max(cursor, event.eventId);
                }
                if (wrapped || cursor > this->safeEventId_.load(std::memory_order_acquire))
                    this->safeEventId_.store(cursor, std::memory_order_release);
                if (wrapped) this->watcher_->beginEventEpoch(cursor);
                else this->watcher_->acknowledgeEventId(cursor);
            }
            if (this->onIndexChanged && std::any_of(batch->begin(), batch->end(), [](const auto& item) {
                return !item.path.empty() || item.flags;
            })) this->onIndexChanged();
#ifdef ME_EVENT_TRACE
            const auto notified = me::eventTrace::now();
            for (const auto& item : *batch) {
                if (!item.path.empty()) me::eventTrace::report(item.path, item.eventId, received,
                                                               queued, started, applied, notified);
            }
#endif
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
