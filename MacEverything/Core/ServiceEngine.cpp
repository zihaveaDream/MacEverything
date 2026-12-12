#include "IndexDurability.h"
#include "CollectorMetrics.h"
#include "ServiceEngine.h"
#include "SubtreeRecords.h"
#include "StringUtils.h"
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

bool pathContainsOrEquals(const std::string& parent, std::string_view child) {
    if (parent.empty()) return false;
    size_t parentLen = parent.size();
    while (parentLen > 1 && parent[parentLen - 1] == '/') {
        parentLen--;
    }
    if (parentLen == 1 && parent[0] == '/') return !child.empty() && child[0] == '/';
    if (child.size() == parentLen && child.compare(0, parentLen, parent, 0, parentLen) == 0) return true;
    return child.size() > parentLen &&
           child.compare(0, parentLen, parent, 0, parentLen) == 0 &&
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

ServiceEngine::Configuration::Configuration(const ServiceConfig& value)
    : ServiceConfig(value),
      roots(scanRoots.empty() ? std::vector<std::string>{scanRoot} : scanRoots),
      contentScope(contentRoots.empty() ? roots : contentRoots),
      exclusions(exclusionsForRoots(roots, excludedPaths)),
      contentExclusions(exclusionsForRoots(contentScope, excludedPaths)),
      allowedSystem(systemAllowedPathsForRoots(roots)),
      allowedContentSystem(systemAllowedPathsForRoots(contentScope)) {
    const auto extra = exclusionsForRoots(contentScope, contentExcludedPaths);
    contentExclusions.insert(contentExclusions.end(), extra.begin(), extra.end());
}

ServiceEngine::ServiceEngine(const ServiceConfig& config)
    : config_(std::make_shared<const Configuration>(config))
{
    engine_ = std::make_shared<SearchEngine>(searchOptionsFromConfig(config));
    watcher_ = std::make_shared<FileSystemWatcher>("live");
    contentIndex_ = std::make_shared<ContentIndex>();
    mutationQueue_ = dispatch_queue_create("com.maceverything.mutation", DISPATCH_QUEUE_SERIAL);
    backgroundGroup_ = dispatch_group_create();
}

ServiceEngine::~ServiceEngine() {
    shutdown();
}

void ServiceEngine::updateConfig(const ServiceConfig& config) {
    auto next = std::make_shared<const Configuration>(config);
    auto previous = std::atomic_exchange_explicit(&config_, std::move(next), std::memory_order_acq_rel);
    if (previous->enablePinyinInitials != config.enablePinyinInitials ||
        previous->enablePathTrigramIndex != config.enablePathTrigramIndex) {
        rebuildSearchOptions_.store(true, std::memory_order_release);
    }
    if (previous->httpPort != config.httpPort) {
        stopHttpServer();
        if (config.httpPort > 0) startHttpServer(config.httpPort);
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
    const auto settings = configuration();
    const auto scanned = std::atomic_load_explicit(&reconciledConfig_, std::memory_order_acquire);
    const auto signature = settings->signature();
    IndexMetadata meta;
    // Timer and shutdown flushes must not certify a changed set of roots
    // with a cursor from the previous scan.
    meta.lastEventId = scanned && (scanned == settings || scanned->signature() == signature)
        ? safeEventId_.load(std::memory_order_acquire) : 0;
    const auto& roots = settings->roots;
    std::string joinedRoots;
    for (size_t i = 0; i < roots.size(); i++) {
        if (i > 0) joinedRoots += ";";
        joinedRoots += roots[i];
    }
    meta.extra[IndexMetadata::kScanRoot] = joinedRoots.empty() ? settings->scanRoot : joinedRoots;
    meta.extra[IndexMetadata::kAppVersion] = kAppVersion;
    meta.extra[IndexMetadata::kRecordFormat] = "v6_flat";
    meta.extra[IndexMetadata::kOSVersion] = PathUtils::getOSVersionString();
    meta.extra["config_signature"] = signature;
    std::string retries;
    for (const auto& path : retryPaths()) retries += std::to_string(path.size()) + ":" + path;
    meta.extra["pending_reconcile_paths"] = std::move(retries);
    return meta;
}

// ═══════════════════════════════════════════════════════
//  Full scan
// ═══════════════════════════════════════════════════════

void ServiceEngine::commitStartup(const std::shared_ptr<IndexPersistence>& store,
                                  const std::shared_ptr<const Configuration>& scanned,
                                  uint64_t cursor, bool replay) {
    auto metadata = buildMetadata();
    const bool current = metadata.extra.at("config_signature") == scanned->signature();
    metadata.lastEventId = current ? cursor : 0;
    if (!current) safeEventId_.store(0, std::memory_order_release);
    if (!IndexDurability::commit(*store, metadata, current && replay)) {
        checkpointBlocked_.store(true, std::memory_order_release);
        rememberRetryPaths(effectiveScanRoots());
        LOG_ERROR("ServiceEngine", "Startup persistence failed; retaining previous cursor");
        return;
    }
    std::atomic_store_explicit(&reconciledConfig_, scanned, std::memory_order_release);
    safeEventId_.store(metadata.lastEventId, std::memory_order_release);
    checkpointBlocked_.store(!current, std::memory_order_release);
}

void ServiceEngine::startFullScan(StartupCallback completion) {
    const auto settings = configuration();
    if (shuttingDown_.load(std::memory_order_acquire)) return;
    isScanning_.store(true, std::memory_order_relaxed);
    stopMonitoring();
    if (!instanceLock_.isLocked()) {
        std::error_code error;
        fs::create_directories(settings->cachePath, error);
        if (!instanceLock_.tryLock(settings->cachePath + "/.instance.lock")) {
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
                auto replacement = std::make_shared<SearchEngine>(searchOptionsFromConfig(*settings));
                replacement->loadRecords(std::move(records));
                this->clearContentIndex();
                auto oldPersistence = this->safePersistence();
                // This engine still reflects the old scan options. A restart
                // before the replacement is durable must reconcile again.
                bool carryRecovery = false;
                if (oldPersistence) {
                    std::lock_guard<std::recursive_mutex> lock(oldPersistence->flushMutex_);
                    // The replacement contains the same replayed prefixes. Keep
                    // their identities, retry metadata and write barrier until
                    // every root is readable, even across repeated option changes.
                    carryRecovery = oldPersistence->recoveryBlocked_ && !oldPersistence->wal_ &&
                        oldPersistence->walPath_ == settings->cachePath + "/index.wal";
                    if (carryRecovery) {
                        oldPersistence->engine_ = replacement;
                        oldPersistence->setContentIndex(this->safeContentIndex());
                        oldPersistence->setContentIndexPersistence(this->safeContentPersistence());
                    } else {
                        oldPersistence->flush(0, true);
                    }
                }
                if (!carryRecovery) this->setPersistence(nullptr);
                oldPersistence.reset();
                this->setEngine(std::move(replacement));
            });
        }
        // The cursor precedes enumeration so changes during the scan replay later.
        const uint64_t scanCursor = FileSystemWatcher::getCurrentSystemEventId();
        auto engine = this->safeEngine();
        __block bool complete = false;
        __block bool scopeReady = false;
        dispatch_sync(this->mutationQueue_, ^{
            scopeReady = settings->roots == this->configuration()->roots &&
                         this->pruneOutsideScanRoots(engine, this->safePersistence());
            if (scopeReady) complete = this->reconcileRoots(settings->roots, engine, true);
        });
        if (!scopeReady) {
            this->isScanning_.store(false, std::memory_order_relaxed);
            if (completion) completion(0, false);
            return;
        }
        if (this->shuttingDown_.load(std::memory_order_acquire)) return;
        // Unreadable subtrees are persisted as retry work together with this cursor.
        auto persistence = this->safePersistence();
        if (!persistence) {
            const auto base = settings->cachePath + "/index";
            persistence = std::make_shared<IndexPersistence>(engine, base + ".bin", base + ".wal",
                                                             base + ".pages", base + ".ptable", base + ".v6");
            this->setPersistence(persistence);
            persistence->attachWAL();
            persistence->setContentIndex(this->safeContentIndex());
        }
        if (complete && IndexDurability::needsRecovery(*persistence)) {
            IndexDurability::recoverAfterReconciliation(*persistence, this->buildMetadata(), [&] {
                return !this->shuttingDown_.load() && settings == this->configuration();
            });
        }
        this->commitStartup(persistence, settings, scanCursor, false);
        this->isScanning_.store(false, std::memory_order_relaxed);
        this->startupCompleted_.store(true, std::memory_order_release);
        const auto runtime = this->configuration();
        if (runtime->realtimeMonitoring) this->startMonitoring(scanCursor);
        if (runtime->automaticMaintenanceEnabled) persistence->startAutoCompaction(300.0, this->watcher_);
        if (runtime->httpPort > 0) this->startHttpServer(runtime->httpPort);
        if (completion) completion(engine->liveRecordCount(), true);
        if (this->configuration()->contentIndexingEnabled) {
            this->setupContentPersistence();
            this->startContentIndexing();
        }
    });
}

// ═══════════════════════════════════════════════════════
//  Incremental load (cached index + background sync)
// ═══════════════════════════════════════════════════════

void ServiceEngine::startIncremental(StartupCallback completion) {
    const auto settings = configuration();
    if (shuttingDown_.load(std::memory_order_acquire)) return;
    isScanning_.store(true, std::memory_order_relaxed);
    startupCompleted_.store(false, std::memory_order_relaxed);
    isSyncing_.store(false, std::memory_order_relaxed);
    stopMonitoring();

    // Acquire single-instance lock
    {
        std::string cacheDir = settings->cachePath;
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
        auto engine = std::make_shared<SearchEngine>(searchOptionsFromConfig(*settings));

        std::string cacheStr = settings->cachePath + "/index.bin";
        std::string walStr   = settings->cachePath + "/index.wal";
        std::string pagesStr = settings->cachePath + "/index.pages";
        std::string ptableStr = settings->cachePath + "/index.ptable";
        std::string v6Str    = settings->cachePath + "/index.v6";

        auto persistence = std::make_unique<IndexPersistence>(
            engine, cacheStr, walStr, pagesStr, ptableStr, v6Str);

        uint64_t lastEventId = persistence->load(settings->signature());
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

            sharedPersistence->attachWAL();
            sharedPersistence->setContentIndex(this->safeContentIndex());
            if (!this->pruneOutsideScanRoots(engine, sharedPersistence)) {
                this->startupCompleted_.store(false, std::memory_order_release);
                this->isScanning_.store(false, std::memory_order_relaxed);
                if (completion) completion(0, false);
                return;
            }
            this->setEngine(engine);
            this->setPersistence(sharedPersistence);
            this->isScanning_.store(false, std::memory_order_relaxed);
            this->isSyncing_.store(true, std::memory_order_relaxed);

            uint32_t count = engine->liveRecordCount();
            if (completion) completion(count, false);

            // HTTP startup is optional launch work. Never hold the cache-ready
            // callback behind socket setup or port probing.
            const auto port = this->configuration()->httpPort;
            if (port > 0) this->startHttpServer(port);

            // Build secondary indices after synchronization has applied its changes.
            // Otherwise a large reconciliation arriving during Phase 2 must be
            // replayed into the newly built indices under the engine's write lock.
            this->backgroundSyncEngine(engine, sharedPersistence, settings, lastEventId, incrementalStart, indexLoadDone);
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
    std::shared_ptr<const Configuration> settings,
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
            ? "configuration changed or incomplete WAL" : "no saved event cursor";
        auto replayDone = std::make_shared<std::atomic<bool>>(false);
        auto replayCursor = std::make_shared<std::atomic<uint64_t>>(lastEventId);
        auto deferredReplayRescans = std::make_shared<std::vector<std::string>>();
        if (lastEventId != 0) {
            auto replayWatcher = std::make_shared<FileSystemWatcher>("replay");
            auto* watcherPtr = replayWatcher.get();
            auto replayFailed = std::make_shared<std::atomic<bool>>(false);
            dispatch_semaphore_t sem = dispatch_semaphore_create(0);
            auto exclusions = this->scanConfig().excludedPaths;
            exclusions.insert(exclusions.end(), settings->hardExcludedPaths.begin(), settings->hardExcludedPaths.end());
            if (!settings->cachePath.empty()) exclusions.push_back(settings->cachePath);
            replayWatcher->setExclusionPaths(std::move(exclusions));
            replayWatcher->setEarlyAbortSemaphore(static_cast<void*>(sem));
            replayWatcher->start(settings->roots, lastEventId,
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
            __block bool complete = false;
            dispatch_sync(this->mutationQueue_, ^{
                complete = this->reconcileRoots(settings->roots, engine, true);
            });
            if (this->shuttingDown_.load(std::memory_order_acquire)) return;
            if (complete && IndexDurability::needsRecovery(*sharedPersistence)) {
                IndexDurability::recoverAfterReconciliation(*sharedPersistence, this->buildMetadata(), [&] {
                    return !this->shuttingDown_.load() && settings == this->configuration();
                });
            }
            resumeCursor = scanCursor;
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
        }
        const auto reconcileFinished = std::chrono::steady_clock::now();
        bufferedWAL.finish();
        this->commitStartup(sharedPersistence, settings, resumeCursor, replaySucceeded);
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
        // The cache-ready callback can change runtime options without
        // changing the scope that was reconciled above.
        const auto runtime = this->configuration();
        if (runtime->realtimeMonitoring) this->startMonitoring(resumeCursor);
        if (runtime->automaticMaintenanceEnabled) sharedPersistence->startAutoCompaction(300.0, this->watcher_);
        if (runtime->contentIndexingEnabled) {
            this->setupContentPersistence();
            this->startContentIndexing();
        }
        if (this->onIndexChanged) this->onIndexChanged();
    });
}

// Called before publishing a cached engine and on the mutation queue for
// explicit rebuilds. Older builds could save the new signature and cursor
// while retaining rows and failed-scan retries from a wider configuration.
bool ServiceEngine::pruneOutsideScanRoots(const std::shared_ptr<SearchEngine>& engine,
                                          const std::shared_ptr<IndexPersistence>& store) {
    const auto settings = configuration();
    const auto& roots = settings->roots;
    if (roots.empty() || std::any_of(roots.begin(), roots.end(), [](const auto& root) {
            return root.empty() || root.front() != '/' || root == "/";
        })) return true;
    const auto inScope = [&](std::string_view path) {
        return std::any_of(roots.begin(), roots.end(), [&](const auto& root) {
            return pathContainsOrEquals(root, path);
        });
    };
    {
        std::lock_guard lock(retryPathsMutex_);
        std::vector<std::string> retries;
        for (const auto& path : pendingRetryPaths_) {
            if (inScope(path)) {
                retries.push_back(path);
            } else {
                for (const auto& root : roots)
                    if (pathContainsOrEquals(path, root)) retries.push_back(root);
            }
        }
        pendingRetryPaths_ = mergeRescanPaths({}, retries);
    }

    // The common case only examines interned parents. Never infer a scope
    // change from a failed stat, an exclusion rule or a partial subtree scan.
    uint32_t offset = 0;
    uint64_t generation = 0;
    std::vector<uint8_t> outside;
    // Recovery has no writable WAL. Its replacement snapshot already starts
    // with a zero cursor and is only published after full reconciliation.
    bool cursorChecked = !store || IndexDurability::needsRecovery(*store);
    for (;;) {
        if (shuttingDown_.load(std::memory_order_acquire) || roots != configuration()->roots) return false;
        std::vector<SearchEngine::MutationOp> removals;
        {
            std::shared_lock lock(engine->mutex_);
            if (!offset || generation != engine->compactionGeneration() ||
                outside.size() != engine->pathPool_.entryCount()) {
                generation = engine->compactionGeneration();
                offset = 0;
                outside.resize(engine->pathPool_.entryCount());
                bool found = false;
                for (uint32_t i = 0; i < outside.size(); ++i) {
                    outside[i] = !inScope(engine->pathPool_.view(i));
                    found |= outside[i];
                }
                if (!found) return true;
            }
            for (; offset < engine->types_.size() && removals.size() < 2048; ++offset) {
                const auto parent = engine->pathIndices_[offset];
                if (!engine->types_[offset] || parent >= outside.size() || !outside[parent]) continue;
                auto path = SearchEngine::makeFullPath(engine->pathPool_.view(parent),
                                                       engine->origNamePool_.view(offset));
                // A root itself can have a row from its previously indexed
                // parent. A folded lookup must still refer to this exact row.
                if (inScope(path) || engine->findIndexForLowerPathUnlocked(me::toLower(path)) != offset) continue;
                removals.push_back({SearchEngine::MutationOp::REMOVE, std::move(path), {}});
            }
        }
        if (removals.empty()) return true;
        if (roots != configuration()->roots) return false;
        if (!cursorChecked) {
            // A crash may reopen the old roots after replaying these removals.
            // Invalidate their cursor before the first WAL mutation. Rows
            // outside an already matching signature need no such barrier.
            auto prior = store->loadedMetadata();
            const auto signature = prior.extra.find("config_signature");
            if (prior.lastEventId && (signature == prior.extra.end() || signature->second != settings->signature())) {
                prior.lastEventId = 0;
                safeEventId_.store(0, std::memory_order_release);
                if (!IndexDurability::commit(*store, prior)) {
                    checkpointBlocked_.store(true, std::memory_order_release);
                    LOG_ERROR("ServiceEngine", "Cannot invalidate previous scan cursor; scope cleanup cancelled");
                    return false;
                }
            }
            cursorChecked = true;
        }
        if (settings->contentIndexingEnabled && safeContentPersistence()) {
            for (const auto& op : removals) updateContentForPath(op.path, true, engine);
        }
        engine->batchMutate(std::move(removals));
        if (store && !IndexDurability::needsRecovery(*store) &&
            !IndexDurability::flushIfLarge(*store, store->loadedMetadata()))
            checkpointBlocked_.store(true, std::memory_order_release);
    }
}

bool ServiceEngine::reconcileRoots(const std::vector<std::string>& roots,
                                    std::shared_ptr<SearchEngine> engine, bool reportProgress) {
    if (shuttingDown_.load(std::memory_order_acquire)) return false;
    DirectoryScanner scanner;
    auto config = scanConfig();
    const auto settings = configuration();
    std::vector<std::string> expanded;
    // A parent repair can span hidden or pattern-excluded explicit roots.
    // Supply those roots to the same scanner even when the repair list
    // was minimized. Directory identity deduplication prevents a second walk.
    for (const auto& extra : settings->roots) {
        if (std::any_of(roots.begin(), roots.end(), [&](const auto& root) {
                return root != extra && pathContainsOrEquals(root, extra);
            }) && std::find(roots.begin(), roots.end(), extra) == roots.end()) {
            if (expanded.empty()) expanded = roots;
            expanded.push_back(extra);
        }
    }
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
    scanner.scan(expanded.empty() ? roots : expanded, config);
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
    ME_ELAPSED(enumeration_ns, scanStart, scanFinished);
    ME_ELAPSED(merge_ns, scanFinished, std::chrono::steady_clock::now());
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
    const auto settings = configuration();
    auto records = scanner.takeResults();
    // Initial construction can build secondary indices once; existing databases
    // retain stable record IDs and only mutate changed paths below.
    if (engine->recordCount() == 0 && !fs::exists(settings->cachePath + "/index.v6")) {
        engine->loadRecords(std::move(records));
        return scanner.failedPaths().empty();
    }
    std::unordered_map<std::string, size_t> fresh;
    fresh.reserve(records.size());
    std::vector<SearchEngine::MutationOp> operations;
    // File events are serialized, but compaction can replace physical IDs
    // between read batches. Keep scanner input intact until the diff is stable.
    std::vector<size_t> changed;
    for (;;) {
        if (shuttingDown_.load(std::memory_order_acquire)) return false;
        fresh.clear();
        operations.clear();
        changed.clear();
        for (size_t i = 0; i < records.size(); ++i)
            fresh.emplace(SearchEngine::makeFullPath(records[i].path, records[i].name), i);
        const bool complete = SubtreeRecords::visit(*engine, roots,
            [&](uint32_t, const FileRecord& old) {
                if (shuttingDown_.load(std::memory_order_acquire)) return false;
                auto path = SearchEngine::makeFullPath(old.path, old.name);
                auto found = fresh.find(path);
                if (found == fresh.end()) {
                    if (scanner.wasPathScannedSuccessfully(path))
                        operations.push_back({SearchEngine::MutationOp::REMOVE, std::move(path), {}});
                    return true;
                }
                const auto& record = records[found->second];
                // Reading a file can update atime, and st_dev is a mount-session
                // identity. Neither means the indexed filename metadata changed.
                if (old.type != record.type || old.size != record.size || old.modTime != record.modTime ||
                    old.birthTime != record.birthTime || old.inode != record.inode) {
                    operations.push_back({SearchEngine::MutationOp::UPDATE, std::move(path), {}});
                    changed.push_back(found->second);
                }
                fresh.erase(found);
                return true;
            });
        if (complete) break;
    }
    auto next = changed.begin();
    for (auto& operation : operations) {
        if (operation.type == SearchEngine::MutationOp::UPDATE)
            operation.record = std::move(records[*next++]);
    }
    for (const auto& entry : fresh) operations.push_back({SearchEngine::MutationOp::UPDATE, entry.first,
                                                         std::move(records[entry.second])});
    LOG_INFO("ServiceEngine", "Reconciliation: " << operations.size() << " changed paths, "
             << scanner.failedPaths().size() << " unreadable subtrees preserved");
    // Initial content recovery enumerates the synchronized engine. A live
    // directory-only notification must also invalidate the previous IDs and
    // schedule reads for eligible new files, even if no file event arrives.
    auto content = settings->contentIndexingEnabled && !operations.empty() && safeContentPersistence()
        ? safeContentIndex() : nullptr;
    const bool refreshContent = content && !content->getExtensions().empty();
    // Bound write-lock duration so searches remain responsive during a large diff.
    for (size_t offset = 0; offset < operations.size(); offset += 2048) {
        if (shuttingDown_.load(std::memory_order_acquire)) return false;
        const size_t end = std::min(offset + 2048, operations.size());
        std::vector<SearchEngine::MutationOp> batch;
        batch.reserve(end - offset);
        std::vector<std::string> reads;
        for (size_t i = offset; i < end; ++i) {
            auto& op = operations[i];
            if (refreshContent) {
                updateContentForPath(op.path, true, engine);
                if (op.type == SearchEngine::MutationOp::UPDATE && op.record.type == 1 &&
                    content->hasAllowedExtension(op.record.name) && settings->allows(op.path, true))
                    reads.push_back(op.path);
            }
            batch.push_back(std::move(op));
        }
        engine->batchMutate(std::move(batch));
        if (auto store = safePersistence(); store && !IndexDurability::needsRecovery(*store) &&
            !IndexDurability::flushIfLarge(*store, store->loadedMetadata())) {
            checkpointBlocked_.store(true, std::memory_order_release);
            // Keep the in-memory diff complete even when the disk fails.
            LOG_ERROR("ServiceEngine", "Reconciliation WAL unavailable; checkpoint suspended");
        }
        for (const auto& path : reads) updateContentForPath(path, false, engine);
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
    return configuration()->roots;
}

ScanConfig ServiceEngine::scanConfig() const {
    const auto settings = configuration();
    ScanConfig config;
    config.excludedPaths = settings->exclusions;
    config.hardExcludedPaths = settings->hardExcludedPaths;
    config.excludedPatterns = settings->excludedPatterns;
    config.systemAllowedPaths = settings->allowedSystem;
    config.includeHidden = settings->includeHidden;
    config.includeSystem = settings->includeSystem;
    config.includeAppBundleContents = settings->includeAppBundleContents;
    return config;
}

bool ServiceEngine::Configuration::allows(const std::string& path, bool content) const {
    auto matches = [&](const auto& paths) {
        return std::any_of(paths.begin(), paths.end(), [&](const auto& prefix) {
            return pathContainsOrEquals(prefix, path);
        });
    };
    const auto& scope = content ? contentScope : roots;
    if ((!scope.empty() && !matches(scope)) || matches(hardExcludedPaths) ||
        matches(content ? contentExclusions : exclusions)) return false;

    if (!includeSystem && isSystemFilteredPath(path) &&
        !matches(content ? allowedContentSystem : allowedSystem)) return false;
    // An event can refer directly to a child of an excluded directory.
    // Match each component below the most specific explicit root, as the
    // directory walk does. A hidden explicit root itself remains selectable.
    size_t start = 0;
    for (const auto& root : scope) {
        if (root.size() > start && pathContainsOrEquals(root, path)) start = root.size();
    }
    while (start < path.size()) {
        if (path[start] == '/') { ++start; continue; }
        const auto end = path.find('/', start);
        const auto name = std::string_view(path).substr(start, end - start);
        if (name == "." || name == ".." || (!includeHidden && name.front() == '.')) return false;
        if (!excludedPatterns.empty()) {
            const std::string component(name);
            for (const auto& pattern : excludedPatterns)
                if (!pattern.empty() && fnmatch(pattern.c_str(), component.c_str(), FNM_CASEFOLD) == 0)
                    return false;
        }
        if (end == std::string::npos) break;
        if (!includeAppBundleContents && name.size() > 4 &&
            strncasecmp(name.data() + name.size() - 4, ".app", 4) == 0) return false;
        start = end + 1;
    }
    return true;
}

bool ServiceEngine::isPathAllowedByConfig(const std::string& path, bool forContent) const {
    return configuration()->allows(path, forContent);
}

std::string ServiceEngine::Configuration::signature() const {
    auto appendList = [](std::ostringstream& out, const std::vector<std::string>& values) {
        out << values.size() << ":";
        for (const auto& value : values) {
            out << value.size() << "=" << value << ";";
        }
    };

    std::ostringstream out;
    out << "v3|roots=";
    appendList(out, roots);
    out << "|excludedPaths=";
    appendList(out, excludedPaths);
    out << "|hardExcludedPaths=";
    appendList(out, hardExcludedPaths);
    out << "|excludedPatterns=";
    appendList(out, excludedPatterns);
    out << "|hidden=" << (includeHidden ? 1 : 0);
    out << "|system=" << (includeSystem ? 1 : 0);
    out << "|bundles=" << (includeAppBundleContents ? 1 : 0);
    out << "|pinyin=" << (enablePinyinInitials ? 1 : 0);
    out << "|pathTrigram=" << (enablePathTrigramIndex ? 1 : 0);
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

    LOG_INFO("ServiceEngine", "shutdown completed");
}

// ═══════════════════════════════════════════════════════
//  Static helpers
// ═══════════════════════════════════════════════════════

bool ServiceEngine::pathEndsWithApp(const std::string& path) {
    const auto end = path.find_last_not_of('/');
    return end != std::string::npos && end >= 4 && path[end - 4] != '/' &&
           strncasecmp(path.data() + end - 3, ".app", 4) == 0;
}
