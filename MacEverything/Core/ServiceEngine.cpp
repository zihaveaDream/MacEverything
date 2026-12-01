#include "ServiceEngine.h"
#include "PathUtils.h"
#include "Logger.h"
#include <sys/stat.h>
#include <filesystem>
#include <fnmatch.h>
#include <sstream>
#include <unordered_map>
#include <cerrno>

namespace fs = std::filesystem;

namespace {

SearchEngineOptions searchOptionsFromConfig(const ServiceConfig& config) {
    SearchEngineOptions options;
    options.enablePinyinInitials = config.enablePinyinInitials;
    options.enablePathTrigramIndex = config.enablePathTrigramIndex;
    options.enablePathIndex = true;
    return options;
}

bool pathContainsOrEquals(const std::string& parent, const std::string& child) {
    if (parent.empty()) return false;
    size_t parentLen = parent.size();
    while (parentLen > 1 && parent[parentLen - 1] == '/') {
        parentLen--;
    }
    if (parentLen == 1 && parent[0] == '/') return !child.empty() && child[0] == '/';
    if (child.size() == parentLen && child.compare(0, parentLen, parent) == 0) return true;
    return child.size() > parentLen &&
           child.compare(0, parentLen, parent) == 0 &&
           child[parentLen] == '/';
}

bool pathContainsComponentPath(const std::string& path, const std::string& componentPath) {
    if (componentPath.empty()) return false;
    size_t pos = path.find(componentPath);
    while (pos != std::string::npos) {
        const bool startsAtComponent = pos == 0 || path[pos - 1] == '/';
        const size_t end = pos + componentPath.size();
        const bool endsAtComponent = end == path.size() || path[end] == '/';
        if (startsAtComponent && endsAtComponent) {
            return true;
        }
        pos = path.find(componentPath, pos + 1);
    }
    return false;
}

bool isSystemFilteredPath(const std::string& path) {
    return path == "/System" ||
           path.rfind("/System/", 0) == 0 ||
           path == "/private/var" ||
           path.rfind("/private/var/", 0) == 0 ||
           pathContainsComponentPath(path, "Library/Caches") ||
           pathContainsComponentPath(path, ".Spotlight-V100") ||
           pathContainsComponentPath(path, ".fseventsd") ||
           pathContainsComponentPath(path, ".Trashes");
}

std::vector<std::string> systemAllowedPathsForRoots(const std::vector<std::string>& roots) {
    std::vector<std::string> allowed;
    allowed.reserve(roots.size());
    for (const auto& root : roots) {
        if (!root.empty() && root != "/" && isSystemFilteredPath(root)) {
            allowed.push_back(root);
        }
    }
    return allowed;
}

bool hasSystemAllowedPath(const std::vector<std::string>& roots, const std::string& path) {
    for (const auto& allowed : systemAllowedPathsForRoots(roots)) {
        if (pathContainsOrEquals(allowed, path)) {
            return true;
        }
    }
    return false;
}

class BufferedStartupWAL {
public:
    explicit BufferedStartupWAL(std::shared_ptr<IndexPersistence> persistence)
        : persistence_(std::move(persistence)) {
        if (persistence_) persistence_->setBufferedWALWrites(true);
    }
    ~BufferedStartupWAL() { finish(); }
    void finish() {
        if (!persistence_) return;
        persistence_->setBufferedWALWrites(false);
        persistence_.reset();
    }
private:
    std::shared_ptr<IndexPersistence> persistence_;
};

std::vector<std::string> exclusionsForRoots(const std::vector<std::string>& roots,
                                            const std::vector<std::string>& excludedPaths) {
    std::vector<std::string> filtered;
    filtered.reserve(excludedPaths.size());

    for (const auto& excluded : excludedPaths) {
        if (excluded.empty()) continue;

        bool overriddenByExplicitRoot = false;
        for (const auto& root : roots) {
            if (pathContainsOrEquals(excluded, root)) {
                overriddenByExplicitRoot = true;
                break;
            }
        }

        if (!overriddenByExplicitRoot) {
            filtered.push_back(excluded);
        }
    }

    return filtered;
}

} // namespace

// ═══════════════════════════════════════════════════════
//  Construction / Destruction
// ═══════════════════════════════════════════════════════

ServiceEngine::ServiceEngine(const ServiceConfig& config)
    : config_(config)
{
    engine_ = std::make_shared<SearchEngine>(searchOptionsFromConfig(config_));
    watcher_ = std::make_shared<FileSystemWatcher>("live");
    contentIndex_ = std::make_shared<ContentIndex>();
    mutationQueue_ = dispatch_queue_create("com.maceverything.mutation", DISPATCH_QUEUE_SERIAL);
    backgroundGroup_ = dispatch_group_create();
    contentIndexingSemaphore_ = dispatch_semaphore_create(0);
}

ServiceEngine::~ServiceEngine() {
    shutdown();
}

void ServiceEngine::updateConfig(const ServiceConfig& config) {
    bool restartHttp = config_.httpPort != config.httpPort;
    if (config_.enablePinyinInitials != config.enablePinyinInitials ||
        config_.enablePathTrigramIndex != config.enablePathTrigramIndex) {
        rebuildSearchOptions_.store(true, std::memory_order_release);
    }
    config_ = config;

    if (restartHttp) {
        stopHttpServer();
        if (config_.httpPort > 0) {
            startHttpServer(config_.httpPort);
        }
    }
}

// ═══════════════════════════════════════════════════════
//  Thread-safe accessors
// ═══════════════════════════════════════════════════════

std::shared_ptr<SearchEngine> ServiceEngine::safeEngine() {
    std::shared_lock lock(engineMutex_);
    return engine_;
}

void ServiceEngine::setEngine(std::shared_ptr<SearchEngine> engine) {
    std::unique_lock lock(engineMutex_);
    engine_ = engine;
}

std::shared_ptr<ContentIndex> ServiceEngine::safeContentIndex() {
    std::shared_lock lock(contentMutex_);
    return contentIndex_;
}

std::shared_ptr<IndexPersistence> ServiceEngine::safePersistence() {
    std::shared_lock lock(persistenceMutex_);
    return persistence_;
}

void ServiceEngine::setPersistence(std::shared_ptr<IndexPersistence> persistence) {
    std::unique_lock lock(persistenceMutex_);
    persistence_ = persistence;
    if (persistence_) persistence_->setMetadataProvider([this] { return this->buildMetadata(); });
}

std::shared_ptr<ContentIndexPersistence> ServiceEngine::safeContentPersistence() {
    std::shared_lock lock(contentPersistenceMutex_);
    return contentPersistence_;
}

void ServiceEngine::setContentPersistence(std::shared_ptr<ContentIndexPersistence> persistence) {
    std::unique_lock lock(contentPersistenceMutex_);
    contentPersistence_ = persistence;
}

// ═══════════════════════════════════════════════════════
//  State queries
// ═══════════════════════════════════════════════════════

uint32_t ServiceEngine::recordCount() {
    auto engine = safeEngine();
    return engine ? engine->recordCount() : 0;
}

uint32_t ServiceEngine::liveRecordCount() {
    auto engine = safeEngine();
    return engine ? engine->liveRecordCount() : 0;
}

// ═══════════════════════════════════════════════════════
//  Metadata builder (pure C++ — no NSProcessInfo)
// ═══════════════════════════════════════════════════════

IndexMetadata ServiceEngine::buildMetadata() {
    IndexMetadata meta;
    meta.lastEventId = safeEventId_.load(std::memory_order_acquire);
    auto roots = effectiveScanRoots();
    std::string joinedRoots;
    for (size_t i = 0; i < roots.size(); i++) {
        if (i > 0) joinedRoots += ";";
        joinedRoots += roots[i];
    }
    meta.extra[IndexMetadata::kScanRoot] = joinedRoots.empty() ? config_.scanRoot : joinedRoots;
    meta.extra[IndexMetadata::kAppVersion] = kAppVersion;
    meta.extra[IndexMetadata::kRecordFormat] = "v6_flat";
    meta.extra[IndexMetadata::kOSVersion] = PathUtils::getOSVersionString();
    meta.extra["config_signature"] = configSignature();
    std::string retries;
    for (const auto& path : retryPaths()) retries += std::to_string(path.size()) + ":" + path;
    meta.extra["pending_reconcile_paths"] = std::move(retries);
    return meta;
}

// ═══════════════════════════════════════════════════════
//  Full scan
// ═══════════════════════════════════════════════════════

void ServiceEngine::startFullScan(StartupCallback completion) {
    if (shuttingDown_.load(std::memory_order_acquire)) return;
    isScanning_.store(true, std::memory_order_relaxed);
    stopMonitoring();
    if (!instanceLock_.isLocked()) {
        std::error_code error;
        fs::create_directories(config_.cachePath, error);
        if (!instanceLock_.tryLock(config_.cachePath + "/.instance.lock")) {
            isScanning_.store(false);
            if (completion) completion(0, false);
            return;
        }
    }
    dispatch_group_async(backgroundGroup_, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        std::lock_guard<std::mutex> startupLock(this->startupWorkMutex_);
        if (this->shuttingDown_.load(std::memory_order_acquire)) return;
        this->stopMonitoring();
        if (this->rebuildSearchOptions_.exchange(false, std::memory_order_acq_rel)) {
            dispatch_sync(this->mutationQueue_, ^{
                auto previous = this->safeEngine();
                std::vector<FileRecord> records;
                records.reserve(previous->liveRecordCount());
                previous->forEachRecordInRange(0, previous->recordCount(),
                    [&](uint32_t, const FileRecord& record, const std::string&) {
                        if (record.type != 0) records.push_back(record);
                    });
                auto replacement = std::make_shared<SearchEngine>(searchOptionsFromConfig(this->config_));
                replacement->loadRecords(std::move(records));
                this->clearContentIndex();
                auto oldPersistence = this->safePersistence();
                if (oldPersistence) oldPersistence->flush(this->buildMetadata(), true);
                this->setPersistence(nullptr);
                oldPersistence.reset();
                this->setEngine(std::move(replacement));
            });
        }
        // The cursor precedes enumeration so changes during the scan replay later.
        const uint64_t scanCursor = FileSystemWatcher::getCurrentSystemEventId();
        auto engine = this->safeEngine();
        dispatch_sync(this->mutationQueue_, ^{
            this->reconcileRoots(this->effectiveScanRoots(), engine, true);
        });
        if (this->shuttingDown_.load(std::memory_order_acquire)) return;
        // Unreadable subtrees are persisted as retry work together with this cursor.
        this->safeEventId_.store(scanCursor, std::memory_order_release);
        this->checkpointBlocked_.store(false, std::memory_order_release);
        auto persistence = this->safePersistence();
        if (!persistence) {
            const auto base = this->config_.cachePath + "/index";
            persistence = std::make_shared<IndexPersistence>(engine, base + ".bin", base + ".wal",
                                                             base + ".pages", base + ".ptable", base + ".v6");
            this->setPersistence(persistence);
            persistence->attachWAL();
            persistence->setContentIndex(this->safeContentIndex());
        }
        persistence->flush(this->buildMetadata(), true);
        this->isScanning_.store(false, std::memory_order_relaxed);
        this->startupCompleted_.store(true, std::memory_order_release);
        if (this->config_.realtimeMonitoring) this->startMonitoring(scanCursor);
        if (this->config_.automaticMaintenanceEnabled) persistence->startAutoCompaction(300.0, this->watcher_);
        if (this->config_.httpPort > 0) this->startHttpServer(this->config_.httpPort);
        if (completion) completion(engine->liveRecordCount(), true);
        if (this->config_.contentIndexingEnabled) {
            this->setupContentPersistence();
            this->startContentIndexing();
        }
    });
}

// ═══════════════════════════════════════════════════════
//  Incremental load (cached index + background sync)
// ═══════════════════════════════════════════════════════

void ServiceEngine::startIncremental(StartupCallback completion) {
    if (shuttingDown_.load(std::memory_order_acquire)) return;
    isScanning_.store(true, std::memory_order_relaxed);
    startupCompleted_.store(false, std::memory_order_relaxed);
    isSyncing_.store(false, std::memory_order_relaxed);
    stopMonitoring();

    // Acquire single-instance lock
    {
        std::string cacheDir = config_.cachePath;
        fs::create_directories(cacheDir);
        std::string lockPath = cacheDir + "/.instance.lock";
        if (!instanceLock_.tryLock(lockPath)) {
            LOG_ERROR("ServiceEngine", "Database is locked by another instance; startup cancelled");
            isScanning_.store(false, std::memory_order_relaxed);
            if (completion) completion(0, false);
            return;
        }
    }

    LOG_INFO("ServiceEngine", "startIncremental from " << effectiveScanRoots().size() << " root(s)");

    dispatch_group_async(backgroundGroup_, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        std::lock_guard<std::mutex> startupLock(this->startupWorkMutex_);
        if (this->shuttingDown_.load(std::memory_order_acquire)) return;
        auto incrementalStart = std::chrono::steady_clock::now();
        auto engine = std::make_shared<SearchEngine>(searchOptionsFromConfig(this->config_));

        std::string cacheStr = config_.cachePath + "/index.bin";
        std::string walStr   = config_.cachePath + "/index.wal";
        std::string pagesStr = config_.cachePath + "/index.pages";
        std::string ptableStr = config_.cachePath + "/index.ptable";
        std::string v6Str    = config_.cachePath + "/index.v6";

        auto persistence = std::make_unique<IndexPersistence>(
            engine, cacheStr, walStr, pagesStr, ptableStr, v6Str);

        uint64_t lastEventId = persistence->load(this->configSignature());
        {
            const auto metadata = persistence->loadedMetadata();
            const auto found = metadata.extra.find("pending_reconcile_paths");
            if (found != metadata.extra.end()) {
                const auto& encoded = found->second;
                size_t offset = 0;
                std::vector<std::string> paths;
                while (offset < encoded.size()) {
                    const auto colon = encoded.find(':', offset);
                    if (colon == std::string::npos || colon - offset > 10) break;
                    size_t length = 0;
                    bool valid = colon > offset;
                    for (size_t i = offset; i < colon; ++i) {
                        if (encoded[i] < '0' || encoded[i] > '9') { valid = false; break; }
                        length = length * 10 + static_cast<size_t>(encoded[i] - '0');
                    }
                    if (!valid || length > encoded.size() - colon - 1) break;
                    paths.push_back(encoded.substr(colon + 1, length));
                    offset = colon + 1 + length;
                }
                this->rememberRetryPaths(paths);
            }
        }
        this->safeEventId_.store(lastEventId, std::memory_order_release);
        this->checkpointBlocked_.store(false, std::memory_order_release);
        if (this->shuttingDown_.load(std::memory_order_acquire)) return;
        auto indexLoadDone = std::chrono::steady_clock::now();
        uint32_t loadedCount = engine->liveRecordCount();

        if (loadedCount > 0) {
            // Have cached index: deliver immediately, then sync in background
            auto sharedPersistence = std::shared_ptr<IndexPersistence>(std::move(persistence));

            bool expected = false;
            if (!this->startupCompleted_.compare_exchange_strong(expected, true,
                    std::memory_order_acq_rel)) {
                return;
            }

            this->setEngine(engine);
            this->setPersistence(sharedPersistence);
            this->isScanning_.store(false, std::memory_order_relaxed);
            this->isSyncing_.store(true, std::memory_order_relaxed);

            sharedPersistence->attachWAL();
            sharedPersistence->setContentIndex(this->safeContentIndex());

            uint32_t count = engine->liveRecordCount();
            if (completion) completion(count, false);

            // HTTP startup is optional launch work. Never hold the cache-ready
            // callback behind socket setup or port probing.
            if (config_.httpPort > 0) {
                this->startHttpServer(config_.httpPort);
            }

            // Build secondary indices after synchronization has applied its changes.
            // Otherwise a large reconciliation arriving during Phase 2 must be
            // replayed into the newly built indices under the engine's write lock.
            this->backgroundSyncEngine(engine, sharedPersistence, lastEventId, incrementalStart, indexLoadDone);
            return;
        }

        // No cache: enumerate once and create persistence against this same engine.
        this->setEngine(engine);
        this->setPersistence(std::shared_ptr<IndexPersistence>(std::move(persistence)));
        this->safePersistence()->attachWAL();
        this->startFullScan(completion);
    });
}

// ═══════════════════════════════════════════════════════
//  Background sync (FSEvents replay or full scan)
// ═══════════════════════════════════════════════════════

void ServiceEngine::runPhase2Completion() {
    // completePhase2() may defer (return with phase2Pending_ still true) when it
    // estimates the secondary indices won't fit in available memory. Without a
    // retry, a single transient memory spike at startup would permanently leave
    // search on the slow linear-scan fallback. Retry with exponential backoff so
    // Phase 2 completes once memory frees up.
    constexpr int kMaxAttempts = 8;
    dispatch_semaphore_t sleeper = dispatch_semaphore_create(0);

    for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
        if (this->shuttingDown_.load(std::memory_order_acquire)) break;

        auto eng = this->safeEngine();
        if (!eng || !eng->isPhase2Pending()) break;  // already built or no engine

        eng->completePhase2();
        if (this->onIndexChanged) this->onIndexChanged();

        if (!eng->isPhase2Pending()) break;  // succeeded — indices active

        if (attempt + 1 >= kMaxAttempts) {
            LOG_WARN("ServiceEngine", "Phase 2 still pending after " << kMaxAttempts
                     << " attempts; secondary indices unbuilt (search uses linear-scan fallback).");
            break;
        }

        // Backoff: 15s, 30s, 60s, 120s, 240s, then capped at 300s.
        int64_t delaySec = int64_t(15) << attempt;
        if (delaySec > 300) delaySec = 300;
        LOG_INFO("ServiceEngine", "Phase 2 deferred (low memory); retrying in " << delaySec << "s");

        // Shutdown-responsive sleep: wake every second to re-check shuttingDown_
        // so teardown isn't blocked waiting out a long backoff interval.
        for (int64_t elapsed = 0; elapsed < delaySec; ++elapsed) {
            if (this->shuttingDown_.load(std::memory_order_acquire)) break;
            dispatch_semaphore_wait(sleeper, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC));
        }
    }

    dispatch_release(sleeper);
}

void ServiceEngine::backgroundSyncEngine(
    std::shared_ptr<SearchEngine> engine,
    std::shared_ptr<IndexPersistence> sharedPersistence,
    uint64_t lastEventId,
    std::chrono::steady_clock::time_point incrementalStart,
    std::chrono::steady_clock::time_point indexLoadDone)
{
    dispatch_group_async(backgroundGroup_, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        std::lock_guard<std::mutex> startupLock(this->startupWorkMutex_);
        if (this->shuttingDown_.load(std::memory_order_acquire)) return;
        if (engine != this->safeEngine()) return; // Superseded by an explicit option rebuild.
        // The saved cursor is not advanced until the final snapshot. A crash
        // during this bounded startup window safely replays from the old cursor,
        // so avoid an fflush/fsync cycle for every changed record.
        BufferedStartupWAL bufferedWAL(sharedPersistence);
        const auto replayStart = std::chrono::steady_clock::now();
        bool replaySucceeded = false;
        std::string replayReason = sharedPersistence->needsReconciliation()
            ? "configuration changed" : "no saved event cursor";
        auto replayDone = std::make_shared<std::atomic<bool>>(false);
        auto replayCursor = std::make_shared<std::atomic<uint64_t>>(lastEventId);
        auto deferredReplayRescans = std::make_shared<std::vector<std::string>>();
        if (lastEventId != 0) {
            auto replayWatcher = std::make_shared<FileSystemWatcher>("replay");
            auto* watcherPtr = replayWatcher.get();
            auto replayFailed = std::make_shared<std::atomic<bool>>(false);
            dispatch_semaphore_t sem = dispatch_semaphore_create(0);
            auto exclusions = this->scanConfig().excludedPaths;
            exclusions.insert(exclusions.end(), this->config_.hardExcludedPaths.begin(), this->config_.hardExcludedPaths.end());
            if (!this->config_.cachePath.empty()) exclusions.push_back(this->config_.cachePath);
            replayWatcher->setExclusionPaths(std::move(exclusions));
            replayWatcher->setEarlyAbortSemaphore(static_cast<void*>(sem));
            replayWatcher->start(this->effectiveScanRoots(), lastEventId,
                [this, engine, watcherPtr, replayFailed, replayCursor, deferredReplayRescans](std::vector<FileSystemWatcher::Event> events) {
                    if (this->shuttingDown_.load(std::memory_order_acquire)) return;
                    // Keep replay callbacks bounded. Directory repairs run once
                    // after HistoryDone, outside the replay timeout window.
                    if (watcherPtr->isJournalTruncated()) { replayFailed->store(true); return; }
                    dispatch_sync(this->mutationQueue_, ^{
                        if (!this->applyFSEvents(events, engine, true, deferredReplayRescans.get()))
                            replayFailed->store(true);
                        if (!replayFailed->load() && !this->checkpointBlocked_.load()) {
                            uint64_t cursor = 0;
                            for (const auto& event : events) cursor = std::max(cursor, event.eventId);
                            auto previous = replayCursor->load(std::memory_order_relaxed);
                            while (previous < cursor && !replayCursor->compare_exchange_weak(previous, cursor,
                                   std::memory_order_release, std::memory_order_relaxed)) {}
                            watcherPtr->acknowledgeEventId(cursor);
                        }
                    });
                }, [replayDone, sem] { replayDone->store(true); dispatch_semaphore_signal(sem); });
            const bool streamStarted = replayWatcher->isRunning();
            // Short waits let shutdown cancel promptly, without freeing captured raw pointers.
            for (int attempt = 0; attempt < 100 && !this->shuttingDown_.load(); ++attempt) {
                if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC)) == 0) break;
                if (replayWatcher->isJournalTruncated() || !replayWatcher->isRunning()) break;
            }
            replayWatcher->stop();
            replaySucceeded = replayDone->load() && !replayFailed->load() && !replayWatcher->isJournalTruncated();
            if (replaySucceeded) replayReason = "journal replay completed";
            else if (!streamStarted) replayReason = "event stream failed to start";
            else if (replayWatcher->isJournalTruncated()) replayReason = "journal history unavailable or dropped";
            else if (replayFailed->load()) replayReason = "event application incomplete";
            else replayReason = "history replay timed out after 10 seconds";
            LOG_INFO("ServiceEngine", "Startup replay: " << replayReason
                     << ", cursor=" << lastEventId
                     << ", raw events=" << replayWatcher->totalEventsReceived());
            dispatch_release(sem);
        }
        const auto replayFinished = std::chrono::steady_clock::now();
        if (this->shuttingDown_.load(std::memory_order_acquire)) return;
        uint64_t resumeCursor = lastEventId;
        if (!replaySucceeded) {
            LOG_INFO("ServiceEngine", "Reconciling cached records by path and metadata: " << replayReason);
            const uint64_t scanCursor = FileSystemWatcher::getCurrentSystemEventId();
            dispatch_sync(this->mutationQueue_, ^{
                this->reconcileRoots(this->effectiveScanRoots(), engine, true);
            });
            if (this->shuttingDown_.load(std::memory_order_acquire)) return;
            resumeCursor = scanCursor;
            this->safeEventId_.store(scanCursor, std::memory_order_release);
            this->checkpointBlocked_.store(false, std::memory_order_release);
        }
        if (replaySucceeded) {
            auto repairs = *deferredReplayRescans;
            const auto retries = this->retryPaths();
            repairs.insert(repairs.end(), retries.begin(), retries.end());
            repairs = minimizeRescanPaths(std::move(repairs));
            if (!repairs.empty()) dispatch_sync(this->mutationQueue_, ^{
                this->reconcileRoots(repairs, engine);
            });
            // Advance the durable cursor only after every replay-requested
            // repair has either completed or been retained in retry metadata.
            resumeCursor = replayCursor->load(std::memory_order_acquire);
            this->safeEventId_.store(resumeCursor, std::memory_order_release);
            this->checkpointBlocked_.store(false, std::memory_order_release);
        }
        const auto reconcileFinished = std::chrono::steady_clock::now();
        bufferedWAL.finish();
        sharedPersistence->flush(this->buildMetadata(), true);
        const auto persistenceFinished = std::chrono::steady_clock::now();
        this->isSyncing_.store(false, std::memory_order_relaxed);
        LOG_INFO("ServiceEngine", "Incremental synchronization finished in "
                 << std::chrono::duration<double>(persistenceFinished - incrementalStart).count()
                 << "s (load " << std::chrono::duration<double>(indexLoadDone - incrementalStart).count()
                 << "s, replay " << std::chrono::duration<double>(replayFinished - replayStart).count()
                 << "s, reconcile " << std::chrono::duration<double>(reconcileFinished - replayFinished).count()
                 << "s, persist " << std::chrono::duration<double>(persistenceFinished - reconcileFinished).count() << "s)");
        // The Phase 2 snapshot now includes startup changes, avoiding a second
        // insertion of the entire reconciliation while holding the search lock.
        if (engine->isPhase2Pending()) {
            dispatch_group_async(this->backgroundGroup_, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                if (this->shuttingDown_.load(std::memory_order_acquire)) return;
                this->runPhase2Completion();
            });
        }
        // Resume from the applied cursor; events in the replay/live handoff are replayed.
        if (this->config_.realtimeMonitoring) this->startMonitoring(resumeCursor);
        if (this->config_.automaticMaintenanceEnabled) sharedPersistence->startAutoCompaction(300.0, this->watcher_);
        if (this->config_.contentIndexingEnabled) {
            this->setupContentPersistence();
            this->startContentIndexing();
        }
        if (this->onIndexChanged) this->onIndexChanged();
    });
}

bool ServiceEngine::reconcileRoots(const std::vector<std::string>& roots,
                                    std::shared_ptr<SearchEngine> engine, bool reportProgress) {
    if (shuttingDown_.load(std::memory_order_acquire)) return false;
    DirectoryScanner scanner;
    auto config = scanConfig();
    config.cancellationFlag = &shuttingDown_;
    dispatch_queue_t progressQueue = nullptr;
    dispatch_source_t progressTimer = nullptr;
    if (reportProgress && onScanProgress) {
        progressQueue = dispatch_queue_create("com.maceverything.scan.progress", DISPATCH_QUEUE_SERIAL);
        progressTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, progressQueue);
        auto progress = onScanProgress;
        auto* scanPtr = &scanner;
        dispatch_source_set_timer(progressTimer, DISPATCH_TIME_NOW, 200 * NSEC_PER_MSEC, 50 * NSEC_PER_MSEC);
        dispatch_source_set_event_handler(progressTimer, ^{
            const auto& stats = scanPtr->getStats();
            progress(stats.fileCount.load(), stats.dirCount.load());
        });
        dispatch_resume(progressTimer);
    }
    const auto scanStart = std::chrono::steady_clock::now();
    scanner.scan(roots, config);
    const auto scanFinished = std::chrono::steady_clock::now();
    if (progressTimer) {
        dispatch_source_cancel(progressTimer);
        dispatch_sync(progressQueue, ^{});
        dispatch_release(progressTimer);
        dispatch_release(progressQueue);
    }
    if (reportProgress && onScanProgress) {
        const auto& stats = scanner.getStats();
        onScanProgress(stats.fileCount.load(), stats.dirCount.load());
    }
    if (scanner.isCancelled()) return false;
    const bool complete = mergeScanResults(roots, scanner, engine);
    LOG_INFO("ServiceEngine", "Reconciled " << roots.size() << " root(s): enumeration "
             << std::chrono::duration<double>(scanFinished - scanStart).count()
             << "s, comparison and mutations "
             << std::chrono::duration<double>(std::chrono::steady_clock::now() - scanFinished).count() << "s");
    if (!shuttingDown_.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lock(retryPathsMutex_);
        for (auto it = pendingRetryPaths_.begin(); it != pendingRetryPaths_.end();) {
            if (scanner.wasPathScannedSuccessfully(*it)) it = pendingRetryPaths_.erase(it);
            else ++it;
        }
        pendingRetryPaths_ = mergeRescanPaths(pendingRetryPaths_, minimizeRescanPaths(scanner.failedPaths()));
    }
    return complete;
}

void ServiceEngine::rememberRetryPaths(const std::vector<std::string>& paths) {
    std::lock_guard<std::mutex> lock(retryPathsMutex_);
    pendingRetryPaths_ = mergeRescanPaths(pendingRetryPaths_, minimizeRescanPaths(paths));
}

std::vector<std::string> ServiceEngine::retryPaths() {
    std::lock_guard<std::mutex> lock(retryPathsMutex_);
    return {pendingRetryPaths_.begin(), pendingRetryPaths_.end()};
}

bool ServiceEngine::mergeScanResults(const std::vector<std::string>& roots,
                                     DirectoryScanner& scanner, std::shared_ptr<SearchEngine> engine) {
    auto records = scanner.takeResults();
    // Initial construction can build secondary indices once; existing databases
    // retain stable record IDs and only mutate changed paths below.
    if (engine->recordCount() == 0 && !fs::exists(config_.cachePath + "/index.v6")) {
        engine->loadRecords(std::move(records));
        return scanner.failedPaths().empty();
    }
    std::unordered_map<std::string, size_t> fresh;
    fresh.reserve(records.size());
    for (size_t i = 0; i < records.size(); ++i) fresh.emplace((records[i].path == "/" ? "/" : records[i].path + "/") + records[i].name, i);
    std::vector<SearchEngine::MutationOp> operations;
    const uint32_t count = engine->recordCount();
    for (uint32_t offset = 0; offset < count; offset += 8192) {
        if (shuttingDown_.load(std::memory_order_acquire)) return false;
        engine->forEachRecordInRange(offset, std::min(8192u, count - offset),
            [&](uint32_t, const FileRecord& old, const std::string&) {
                if (old.type == 0) return;
                const std::string path = (old.path == "/" ? "/" : old.path + "/") + old.name;
                bool inScope = false;
                for (const auto& root : roots) {
                    if (pathContainsOrEquals(root, path) && path != root) { inScope = true; break; }
                }
                if (!inScope) return;
                auto found = fresh.find(path);
                if (found == fresh.end()) {
                    if (scanner.wasPathScannedSuccessfully(path))
                        operations.push_back({SearchEngine::MutationOp::REMOVE, path, {}});
                    return;
                }
                auto& record = records[found->second];
                // Reading a file can update atime, and st_dev is a mount-session
                // identity. Neither means the indexed filename metadata changed.
                if (old.type != record.type || old.size != record.size || old.modTime != record.modTime ||
                    old.birthTime != record.birthTime || old.inode != record.inode) {
                    operations.push_back({SearchEngine::MutationOp::UPDATE, path, std::move(record)});
                }
                fresh.erase(found);
            });
    }
    for (const auto& entry : fresh) operations.push_back({SearchEngine::MutationOp::UPDATE, entry.first,
                                                         std::move(records[entry.second])});
    LOG_INFO("ServiceEngine", "Reconciliation: " << operations.size() << " changed paths, "
             << scanner.failedPaths().size() << " unreadable subtrees preserved");
    // Bound write-lock duration so searches remain responsive during a large diff.
    for (size_t offset = 0; offset < operations.size(); offset += 2048) {
        if (shuttingDown_.load(std::memory_order_acquire)) return false;
        const size_t end = std::min(offset + 2048, operations.size());
        std::vector<SearchEngine::MutationOp> batch;
        batch.reserve(end - offset);
        for (size_t i = offset; i < end; ++i) batch.push_back(std::move(operations[i]));
        engine->batchMutate(std::move(batch));
    }
    return scanner.failedPaths().empty();
}

// ═══════════════════════════════════════════════════════
//  Compaction
// ═══════════════════════════════════════════════════════

void ServiceEngine::compactIndex() {
    LOG_INFO("ServiceEngine", "compactIndex started");
    auto persistence = safePersistence();
    if (persistence && watcher_) {
        LOG_TIMER("ServiceEngine", "compactIndex");
        uint64_t eventId = safeEventId_.load(std::memory_order_acquire);
        persistence->setContentIndex(safeContentIndex());
        persistence->setContentIndexPersistence(safeContentPersistence());
        persistence->compact(eventId);
    }
}

std::vector<std::string> ServiceEngine::effectiveScanRoots() const {
    if (!config_.scanRoots.empty()) return config_.scanRoots;
    return {config_.scanRoot};
}

ScanConfig ServiceEngine::scanConfig() const {
    ScanConfig config;
    auto roots = effectiveScanRoots();
    config.excludedPaths = exclusionsForRoots(roots, config_.excludedPaths);
    config.hardExcludedPaths = config_.hardExcludedPaths;
    config.excludedPatterns = config_.excludedPatterns;
    config.systemAllowedPaths = systemAllowedPathsForRoots(roots);
    config.includeHidden = config_.includeHidden;
    config.includeSystem = config_.includeSystem;
    config.includeAppBundleContents = config_.includeAppBundleContents;
    return config;
}

bool ServiceEngine::isPathAllowedByConfig(const std::string& path, bool forContent) const {
    const auto& roots = forContent && !config_.contentRoots.empty()
        ? config_.contentRoots
        : effectiveScanRoots();
    bool insideRoot = roots.empty();
    for (const auto& root : roots) {
        if (pathContainsOrEquals(root, path)) {
            insideRoot = true;
            break;
        }
    }
    if (!insideRoot) return false;
    for (const auto& excluded : config_.hardExcludedPaths) {
        if (pathContainsOrEquals(excluded, path)) return false;
    }

    std::vector<std::string> excluded = exclusionsForRoots(roots, config_.excludedPaths);
    if (forContent) {
        auto contentExcluded = exclusionsForRoots(roots, config_.contentExcludedPaths);
        excluded.insert(excluded.end(), contentExcluded.begin(), contentExcluded.end());
    }
    for (const auto& ex : excluded) {
        if (ex.empty()) continue;
        if (pathContainsOrEquals(ex, path)) {
            return false;
        }
    }

    size_t slash = path.rfind('/');
    std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
    if (!config_.includeHidden && !name.empty() && name[0] == '.') return false;
    if (!config_.includeSystem &&
        isSystemFilteredPath(path) &&
        !hasSystemAllowedPath(roots, path)) {
        return false;
    }

    for (const auto& pattern : config_.excludedPatterns) {
        if (!pattern.empty() && fnmatch(pattern.c_str(), name.c_str(), FNM_CASEFOLD) == 0) {
            return false;
        }
    }
    return true;
}

std::string ServiceEngine::configSignature() const {
    auto appendList = [](std::ostringstream& out, const std::vector<std::string>& values) {
        out << values.size() << ":";
        for (const auto& value : values) {
            out << value.size() << "=" << value << ";";
        }
    };

    std::ostringstream out;
    out << "v3|roots=";
    appendList(out, effectiveScanRoots());
    out << "|excludedPaths=";
    appendList(out, config_.excludedPaths);
    out << "|hardExcludedPaths=";
    appendList(out, config_.hardExcludedPaths);
    out << "|excludedPatterns=";
    appendList(out, config_.excludedPatterns);
    out << "|hidden=" << (config_.includeHidden ? 1 : 0);
    out << "|system=" << (config_.includeSystem ? 1 : 0);
    out << "|bundles=" << (config_.includeAppBundleContents ? 1 : 0);
    out << "|pinyin=" << (config_.enablePinyinInitials ? 1 : 0);
    out << "|pathTrigram=" << (config_.enablePathTrigramIndex ? 1 : 0);
    return out.str();
}

// ═══════════════════════════════════════════════════════
//  HTTP Server
// ═══════════════════════════════════════════════════════

void ServiceEngine::startHttpServer(uint16_t port) {
    std::unique_lock lock(engineMutex_); // unique_lock: creates/mutates httpServer_
    if (!httpServer_) {
        httpServer_ = std::make_shared<HttpServer>();
    }
    if (adminCallbacks.onRebuildIndex || adminCallbacks.onRebuildContentIndex) {
        httpServer_->setAdminCallbacks(adminCallbacks);
    }
    bool ok = httpServer_->start(port,
        [this]() -> std::shared_ptr<SearchEngine> { return this->safeEngine(); },
        [this]() -> std::shared_ptr<ContentIndex> { return this->safeContentIndex(); });
    if (!ok) {
        LOG_ERROR("ServiceEngine", "HTTP server failed to start on port " << port);
        return;
    }

}

void ServiceEngine::stopHttpServer() {
    std::shared_ptr<HttpServer> server;
    {
        std::shared_lock lock(engineMutex_);
        server = httpServer_;
    }
    // Request threads resolve database engines under engineMutex_; never hold
    // that mutex while waiting for those threads to finish.
    if (server) server->stop();
}

// ═══════════════════════════════════════════════════════
//  Shutdown
// ═══════════════════════════════════════════════════════

void ServiceEngine::shutdown() {
    bool expected = false;
    if (!shuttingDown_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return; // Already shutting down or shut down
    }

    stopHttpServer();
    LOG_INFO("ServiceEngine", "shutdown started");

    cancelContentIndexing_.store(true, std::memory_order_relaxed);
    contentIndexGeneration_.fetch_add(1, std::memory_order_acq_rel);

    // Stop event/timer producers, then join every block that captures this.
    // Releasing after an arbitrary timeout leaves scanners and callbacks using freed state.
    stopMonitoring();
    dispatch_group_wait(backgroundGroup_, DISPATCH_TIME_FOREVER);
    dispatch_sync(mutationQueue_, ^{});
    stopMonitoring(); // A startup already in flight may have reached monitoring before cancellation.
    isScanning_.store(false);
    isSyncing_.store(false);
    // Final compaction
    auto persistence = safePersistence();
    if (persistence) {
        persistence->setContentIndex(safeContentIndex());
        persistence->setContentIndexPersistence(safeContentPersistence());
        persistence->compact(buildMetadata(), /*force=*/true);
        persistence->setMetadataProvider({});
    }
    auto cp = safeContentPersistence();
    if (cp) {
        cp->compact(/*force=*/true);
    }

    // Release GCD objects
    if (mutationQueue_) {
        dispatch_release(mutationQueue_);
        mutationQueue_ = nullptr;
    }
    if (backgroundGroup_) {
        dispatch_release(backgroundGroup_);
        backgroundGroup_ = nullptr;
    }
    if (contentIndexingSemaphore_) {
        dispatch_release(contentIndexingSemaphore_);
        contentIndexingSemaphore_ = nullptr;
    }

    LOG_INFO("ServiceEngine", "shutdown completed");
}

// ═══════════════════════════════════════════════════════
//  Static helpers
// ═══════════════════════════════════════════════════════

bool ServiceEngine::isInsideAppBundle(const std::string& path) {
    size_t pos = 0;
    while ((pos = path.find(".app/", pos)) != std::string::npos) {
        if (pos >= 1 && path[pos - 1] != '/') {
            return true;
        }
        pos += 5;
    }
    return false;
}

bool ServiceEngine::pathEndsWithApp(const std::string& path) {
    return path.size() > 4 &&
           path[path.size()-4] == '.' && path[path.size()-3] == 'a' &&
           path[path.size()-2] == 'p' && path[path.size()-1] == 'p';
}
