#pragma once
#include "SearchEngine.h"
#include "ContentIndex.h"
#include "ContentIndexPersistence.h"
#include "IndexPersistence.h"
#include "FileSystemWatcher.h"
#include "DirectoryScanner.h"
#include "HttpServer.h"
#include "InstanceLock.h"
#include "RescanDebounce.h"
#include <memory>
#include <atomic>
#include <shared_mutex>
#include <set>
#include <semaphore>
#include <chrono>
#include <functional>
#include <string>
#include <dispatch/dispatch.h>

/// Configuration for ServiceEngine.
struct ServiceConfig {
    std::string scanRoot = "/";
    std::vector<std::string> scanRoots;
    std::vector<std::string> excludedPaths;
    std::vector<std::string> hardExcludedPaths;
    std::vector<std::string> excludedPatterns;
    std::vector<std::string> contentRoots;
    std::vector<std::string> contentExcludedPaths;
    std::string cachePath;   // e.g. ~/Library/Caches/com.maceverything.app
    std::string logPath;     // e.g. ~/Library/Logs/MacEverything
    uint16_t httpPort = 0;   // 0 = no HTTP server; >0 = auto-start after index is ready
    bool includeHidden = false;
    bool includeSystem = false;
    bool includeAppBundleContents = false;
    bool realtimeMonitoring = true;
    bool contentIndexingEnabled = true;
    bool automaticMaintenanceEnabled = true;
    bool enablePinyinInitials = true;
    bool enablePathTrigramIndex = true;
};

/// Pure C++ orchestration engine — owns all core objects and lifecycle.
/// Bridge (GUI) and CLI daemon both instantiate this class.
class ServiceEngine {
public:
    // ── Callbacks set by caller ──
    using IndexChangedCallback = std::function<void()>;
    using ScanProgressCallback = std::function<void(uint64_t scanned, uint64_t dirs)>;
    using ContentProgressCallback = std::function<void(uint64_t indexed, uint64_t total)>;
    using ContentCompleteCallback = std::function<void(uint32_t totalIndexed)>;
    using StartupCallback = std::function<void(uint32_t totalRecords, bool didFullScan)>;

    explicit ServiceEngine(const ServiceConfig& config);
    ~ServiceEngine();

    ServiceEngine(const ServiceEngine&) = delete;
    ServiceEngine& operator=(const ServiceEngine&) = delete;

    // ── Lifecycle ──
    void startFullScan(StartupCallback completion);
    void startIncremental(StartupCallback completion);
    void shutdown();

    // ── HTTP ──
    void startHttpServer(uint16_t port);
    void stopHttpServer();
    void updateConfig(const ServiceConfig& config);

    // ── Public operations ──
    void rescanSubtree(const std::string& dir);
    void rebuildContentIndex();
    void clearContentIndex();
    void compactIndex();

    // ── Thread-safe accessors ──
    std::shared_ptr<SearchEngine> safeEngine();
    std::shared_ptr<ContentIndex> safeContentIndex();
    std::shared_ptr<IndexPersistence> safePersistence();
    std::shared_ptr<ContentIndexPersistence> safeContentPersistence();

    // ── State queries ──
    bool isScanning() const  { return isScanning_.load(std::memory_order_relaxed); }
    bool isMonitoring() const { return isMonitoring_.load(std::memory_order_relaxed); }
    bool isSyncing() const   { return isSyncing_.load(std::memory_order_relaxed); }

    uint32_t recordCount();
    uint32_t liveRecordCount();

    // ── Callbacks (set before starting) ──
    IndexChangedCallback onIndexChanged;
    ScanProgressCallback onScanProgress;
    ContentProgressCallback onContentIndexProgress;
    ContentCompleteCallback onContentIndexComplete;

    // ── Admin callbacks for HttpServer ──
    HttpServer::AdminCallbacks adminCallbacks;

private:
    struct Configuration;
    // ── Internal methods (ServiceEngine.cpp) ──
    void setEngine(std::shared_ptr<SearchEngine> engine);
    void setPersistence(std::shared_ptr<IndexPersistence> persistence);
    void setContentPersistence(std::shared_ptr<ContentIndexPersistence> persistence);
    void backgroundSyncEngine(std::shared_ptr<SearchEngine> engine,
                              std::shared_ptr<IndexPersistence> persistence,
                              std::shared_ptr<const Configuration> settings,
                              uint64_t lastEventId,
                              std::chrono::steady_clock::time_point incrementalStart,
                              std::chrono::steady_clock::time_point indexLoadDone);
    // Build Phase 2 secondary indices, retrying with backoff when
    // SearchEngine::completePhase2() defers due to transient memory pressure.
    // Runs as a single background block tracked by backgroundGroup_.
    void runPhase2Completion();
    IndexMetadata buildMetadata();
    void commitStartup(const std::shared_ptr<IndexPersistence>& store,
                       const std::shared_ptr<const Configuration>& scanned, uint64_t cursor, bool replay);
    bool pruneOutsideScanRoots(const std::shared_ptr<SearchEngine>& engine,
                               const std::shared_ptr<IndexPersistence>& store);
    void rememberRetryPaths(const std::vector<std::string>& paths);
    std::vector<std::string> retryPaths();

    // ── FSEvents methods (ServiceEngine+FSEvents.cpp) ──
    bool applyFSEvents(const std::vector<FileSystemWatcher::Event>& events,
                       std::shared_ptr<SearchEngine> engine,
                       bool deferRescans = false,
                       std::vector<std::string>* deferredRescanPaths = nullptr);
    void startMonitoring(uint64_t sinceEventId = 0);
    bool reconcileRoots(const std::vector<std::string>& roots, std::shared_ptr<SearchEngine> engine, bool reportProgress = false);
    bool mergeScanResults(const std::vector<std::string>& roots, DirectoryScanner& scanner,
                          std::shared_ptr<SearchEngine> engine);
    void stopMonitoring();
    void scheduleRescanForPaths(const std::vector<std::string>& paths);
    void flushPendingRescans();

    // ── Content methods (ServiceEngine+Content.cpp) ──
    void startContentIndexing();
    void setupContentPersistence();
    void refreshContentFile(const std::string& path, const std::shared_ptr<SearchEngine>& engine,
                            const std::shared_ptr<ContentIndex>& index, uint64_t generation);
    void updateContentForPath(const std::string& fullPath, bool removed,
                              std::shared_ptr<SearchEngine> engine);

    // ── Static helpers ──
    static bool pathEndsWithApp(const std::string& path);
    std::vector<std::string> effectiveScanRoots() const;
    ScanConfig scanConfig() const;
    bool isPathAllowedByConfig(const std::string& path, bool forContent) const;

    // Freeze matching rules with the configuration that produced them.
    struct Configuration : ServiceConfig {
        explicit Configuration(const ServiceConfig&);
        std::vector<std::string> roots, contentScope;
        std::vector<std::string> exclusions, contentExclusions;
        std::vector<std::string> allowedSystem, allowedContentSystem;
        bool allows(const std::string& path, bool content) const;
        std::string signature() const;
    };
    std::shared_ptr<const Configuration> config_;
    // A cursor is valid only for the scope that finished reconciliation.
    std::shared_ptr<const Configuration> reconciledConfig_;
    std::shared_ptr<const Configuration> configuration() const {
        return std::atomic_load_explicit(&config_, std::memory_order_acquire);
    }

    // ── Core objects ──
    std::shared_ptr<SearchEngine> engine_;
    std::shared_ptr<FileSystemWatcher> watcher_;
    std::shared_ptr<ContentIndex> contentIndex_;
    std::shared_ptr<IndexPersistence> persistence_;
    std::shared_ptr<ContentIndexPersistence> contentPersistence_;
    std::shared_ptr<HttpServer> httpServer_;
    InstanceLock instanceLock_;

    // ── Thread safety ──
    std::shared_mutex engineMutex_;
    std::shared_mutex contentMutex_;
    std::shared_mutex persistenceMutex_;
    std::shared_mutex contentPersistenceMutex_;

    // ── Dispatch queues & groups ──
    dispatch_queue_t mutationQueue_;
    dispatch_group_t backgroundGroup_;

    // ── Atomic flags ──
    std::mutex startupWorkMutex_;
    std::atomic<bool> rebuildSearchOptions_{false};
    std::atomic<uint64_t> safeEventId_{0};
    std::atomic<bool> checkpointBlocked_{false};
    std::atomic<bool> isScanning_{false};
    std::atomic<bool> isMonitoring_{false};
    std::atomic<bool> isContentIndexing_{false};
    std::atomic<bool> shuttingDown_{false};
    std::atomic<bool> startupCompleted_{false};
    std::atomic<bool> isSyncing_{false};
    std::atomic<bool> cancelContentIndexing_{false};
    std::atomic<uint64_t> contentIndexGeneration_{0};
    std::counting_semaphore<2> contentReadSlots_{2};
    std::recursive_mutex contentCommitMutex_;
    std::set<std::string> pendingContentPaths_;
    bool contentWorkerRunning_ = false;

    std::mutex retryPathsMutex_;
    std::set<std::string> pendingRetryPaths_;

    // ── Rescan debounce state ──
    std::mutex pendingRescanMutex_;
    std::set<std::string> pendingRescanPaths_;
    dispatch_source_t rescanDebounceTimer_ = nullptr;
    std::unordered_map<std::string, std::chrono::steady_clock::time_point> lastRescanTime_;

    // ── Constants ──
    static constexpr double kRescanDebounceDelaySec = 5.0;
    static constexpr double kRescanThrottleIntervalSec = 300.0;
    static constexpr const char* kAppVersion = "1.1.0";
};
