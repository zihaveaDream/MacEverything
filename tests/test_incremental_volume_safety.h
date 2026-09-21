#pragma once
#include <fstream>
#include <sys/stat.h>
#include <fcntl.h>

static void runStartupReconciliationRegression(const fs::path& base) {
    const auto root = base / "startup-reconciliation" / "searchable-path";
    const auto cache = base / "startup-reconciliation-cache";
    fs::create_directories(root);
    fs::create_directories(cache);
    constexpr int originalFiles = 320;
    constexpr int removedFiles = 12;
    constexpr int changedFiles = 96;
    constexpr time_t oldModTime = 1700000000;
    constexpr time_t newModTime = 1800000000;
    constexpr time_t addedModTime = 1900000000;
    auto fileName = [](int i) {
        return std::string(i % 4 == 0 ? "文件报告-" : "startup-record-") +
            std::to_string(1000 + i) + ".txt";
    };
    auto writeFixture = [](const fs::path& path, size_t size, time_t modTime) {
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        file << std::string(size, 'x');
        file.close();
        const struct timespec times[2] = {{1600000000, 0}, {modTime, 0}};
        return !file.fail() && utimensat(AT_FDCWD, path.c_str(), times, 0) == 0;
    };
    bool prepared = true;
    for (int i = 0; i < originalFiles; ++i)
        prepared = writeFixture(root / fileName(i), 3, oldModTime + i) && prepared;
    check(prepared, "Startup regression creates its bounded file fixture with known timestamps");
    if (!prepared) return;

    // A legacy snapshot requests safe reconciliation while remaining searchable.
    // Keep all files in one path to exercise batched changes to the path index.
    {
        DirectoryScanner scanner;
        scanner.scan(root.string());
        SearchEngine cached;
        cached.loadRecords(scanner.takeResults());
        check(cached.liveRecordCount() == originalFiles, "Startup regression caches all original files");
        FlatIndexWriter writer((cache / "index.v6").string());
        IndexMetadata metadata;
        metadata.lastEventId = 0;
        metadata.extra["config_signature"] = "legacy-startup-regression";
        const bool saved = writer.fullRewrite(cached, metadata);
        check(saved, "Startup regression writes a legacy snapshot with no journal cursor");
        if (!saved) return;
    }
    for (int i = 0; i < removedFiles; ++i)
        prepared = fs::remove(root / fileName(i)) && prepared;
    // Stay below the automatic compaction threshold so synchronization must
    // finish the deferred search-index build without a full compaction.
    for (int i = removedFiles; i < removedFiles + changedFiles; ++i)
        prepared = writeFixture(root / fileName(i), 64 + i, newModTime + i) && prepared;
    const std::string addedName = "项目总结.txt";
    prepared = writeFixture(root / addedName, 111, addedModTime) && prepared;
    check(prepared, "Startup regression changes metadata, deletes files and adds a Chinese filename");
    if (!prepared) return;

    ServiceConfig config;
    config.scanRoots = {root.string()};
    config.cachePath = cache.string();
    config.contentIndexingEnabled = false;
    config.realtimeMonitoring = false;
    config.automaticMaintenanceEnabled = false;
    auto queryContains = [](const std::shared_ptr<SearchEngine>& engine,
                            const std::string& query, const std::string& name) {
        for (uint32_t index : engine->query(query))
            if (engine->getRecord(index).name == name) return true;
        return false;
    };
    auto verifyCurrentRecords = [&](const std::shared_ptr<SearchEngine>& engine) {
        bool metadataMatches = true;
        for (int i = removedFiles; i < originalFiles; ++i) {
            const auto index = engine->indexForPath((root / fileName(i)).string());
            if (index == UINT32_MAX) { metadataMatches = false; continue; }
            const auto record = engine->getRecord(index);
            const bool changed = i < removedFiles + changedFiles;
            metadataMatches &= record.size == static_cast<uint64_t>(changed ? 64 + i : 3) &&
                record.modTime == (changed ? newModTime : oldModTime) + i;
        }
        check(metadataMatches, "Startup synchronization preserves every changed size and modification time");
        bool deletionsMatch = true;
        for (int i = 0; i < removedFiles; ++i)
            deletionsMatch &= engine->indexForPath((root / fileName(i)).string()) == UINT32_MAX &&
                engine->query(fileName(i)).empty();
        check(deletionsMatch, "Startup synchronization removes genuinely deleted files from name searches");
        const auto addedIndex = engine->indexForPath((root / addedName).string());
        check(addedIndex != UINT32_MAX && engine->getRecord(addedIndex).size == 111 &&
            engine->getRecord(addedIndex).modTime == addedModTime,
            "Startup synchronization inserts the new file with its current metadata");
        check(engine->liveRecordCount() == originalFiles - removedFiles + 1,
            "Startup synchronization has exactly the expected surviving files");
        const auto recent = engine->recentIndices(2);
        check(recent.size() == 2 && engine->getRecord(recent[0]).name == addedName &&
            engine->getRecord(recent[1]).name == fileName(removedFiles + changedFiles - 1),
            "Recent files reflect synchronized modification times after the old cache was queried");
        check(queryContains(engine, "wjbg", fileName(16)) && queryContains(engine, "xmzj", addedName),
            "Pinyin searches find both changed and newly added Chinese filenames after startup");
        const auto pathResults = engine->query("searchable-path");
        check(pathResults.size() == originalFiles - removedFiles + 1 &&
            queryContains(engine, "searchable-path", addedName) &&
            !queryContains(engine, "searchable-path", fileName(0)),
            "Path searches include all surviving and added files and exclude deleted files");
    };

    for (int launch = 0; launch < 2; ++launch) {
        ServiceEngine service(config);
        auto published = dispatch_semaphore_create(0);
        bool cachedStartup = false;
        bool publishedRecordsCorrect = false;
        service.startIncremental([&](uint32_t count, bool didFullScan) {
            cachedStartup = !didFullScan;
            const auto engine = service.safeEngine();
            if (launch == 0) {
                const auto index = engine->indexForPath((root / fileName(13)).string());
                publishedRecordsCorrect = count == originalFiles && index != UINT32_MAX &&
                    engine->getRecord(index).size == 3 && engine->getRecord(index).modTime == oldModTime + 13 &&
                    queryContains(engine, fileName(13), fileName(13)) &&
                    queryContains(engine, fileName(1), fileName(1)) && engine->query(addedName).empty();
            } else {
                const auto index = engine->indexForPath((root / addedName).string());
                publishedRecordsCorrect = count == originalFiles - removedFiles + 1 &&
                    index != UINT32_MAX && engine->getRecord(index).modTime == addedModTime &&
                    engine->query(fileName(1)).empty();
            }
            engine->recentIndices(2); // Exercise invalidation of a cache populated before synchronization.
            dispatch_semaphore_signal(published);
        });
        const bool publishedInTime = dispatch_semaphore_wait(published,
            dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC)) == 0;
        check(publishedInTime, "Startup publishes its cached database within the bounded deadline");
        if (!publishedInTime) {
            service.shutdown(); // Drain callbacks before their captures or semaphore are released.
            dispatch_release(published);
            return;
        }
        check(cachedStartup, "Startup and restart use their persisted database before synchronization");
        check(publishedRecordsCorrect, launch == 0
            ? "Startup publishes searchable old records before reconciling on-disk changes"
            : "Restart immediately publishes synchronized additions, deletions and metadata from disk");
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        bool synchronized = false;
        while (std::chrono::steady_clock::now() < deadline) {
            const auto engine = service.safeEngine();
            if (!service.isScanning() && !service.isSyncing() && engine && !engine->isPhase2Pending()) {
                synchronized = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        check(synchronized, "Background reconciliation and search index construction finish within the deadline");
        if (synchronized) verifyCurrentRecords(service.safeEngine());
        service.shutdown();
        dispatch_release(published);
        if (!synchronized) return;
    }
}

static void runIncrementalVolumeSafetyTests() {
    std::cout << "\n=== Incremental index safety and scoped reconciliation ===\n";
    const auto base = fs::temp_directory_path() / ("maceverything_incremental_safety_" + std::to_string(getpid()));
    fs::remove_all(base);
    fs::create_directories(base / "data" / "protected");
    std::ofstream(base / "data" / "stable.txt") << "stable";
    std::ofstream(base / "data" / "obsolete.txt") << "obsolete";
    std::ofstream(base / "data" / "protected" / "retained.txt") << "retained";
    const std::string root = (base / "data").string();

    {
        const auto path = root + "/stable.txt";
        const struct timespec times[2] = {{1600000000, 0}, {1700000000, 0}};
        check(utimensat(AT_FDCWD, path.c_str(), times, 0) == 0,
              "Timestamp regression fixture has distinct access and modification times");
        struct stat expected {};
        check(lstat(path.c_str(), &expected) == 0, "Timestamp fixture can be verified with lstat");
        DirectoryScanner scanner;
        scanner.scan(root);
        bool found = false;
        for (const auto& record : scanner.takeResults()) {
            if (record.name != "stable.txt") continue;
            found = true;
            check(record.modTime == expected.st_mtime && record.modTime == times[1].tv_sec,
                  "Bulk scanner modification time matches lstat, not access time");
            check(record.accessTime == expected.st_atime && record.accessTime == times[0].tv_sec,
                  "Bulk scanner access time matches lstat, not modification time");
            check(record.birthTime == expected.st_birthtime, "Bulk scanner creation time matches lstat");
        }
        check(found, "Timestamp fixture is present in bulk scan results");
    }

    {
        DirectoryScanner scanner;
        ScanConfig config;
        config.maxThreads = 1;
        config.restrictToRootDevice = true;
        config.hardExcludedPaths = {(base / "data" / "protected").string()};
        scanner.scan(std::vector<std::string>{root}, config);
        auto records = scanner.takeResults();
        bool retained = false;
        for (const auto& record : records) retained |= record.name == "retained.txt";
        check(!retained, "Scanner hard exclusions prune descendants");
        scanner.scan(std::vector<std::string>{config.hardExcludedPaths.front()}, config);
        check(scanner.takeResults().empty(), "An explicit root cannot override a hard exclusion");
        scanner.scan(std::vector<std::string>{root + "/missing"}, config);
        check(scanner.getStats().errorCount.load() > 0, "Missing scan roots report errors");
        check(!scanner.wasPathScannedSuccessfully(root + "/missing/retained.txt"),
              "A missing root never authorizes cached-record deletion");
        config.hardExcludedPaths.clear();
        if (geteuid() != 0 && chmod((root + "/protected").c_str(), 0) == 0) {
            scanner.scan(std::vector<std::string>{root}, config);
            check(!scanner.wasPathScannedSuccessfully(root + "/protected/retained.txt"),
                  "Unreadable descendants preserve their cached scope");
            check(scanner.wasPathScannedSuccessfully(root + "/stable.txt"),
                  "A failed subtree does not block reconciliation of readable siblings");
            chmod((root + "/protected").c_str(), 0700);
        }
    }
    {
        FileSystemWatcher watcher("checkpoint-test");
        watcher.acknowledgeEventId(123);
        watcher.acknowledgeEventId(100);
        check(watcher.getLastEventId() == 123, "Applied event watermark is monotonic");
        check(watcher.getLastReceivedEventId() == 0, "Acknowledgement is independent from event receipt");
    }

    ServiceConfig config;
    config.scanRoots = {root};
    config.cachePath = (base / "cache").string();
    config.contentIndexingEnabled = false;
    config.realtimeMonitoring = false;
    config.automaticMaintenanceEnabled = false;
    auto waitForScan = [](ServiceEngine& service) {
        auto done = dispatch_semaphore_create(0);
        service.startFullScan([done](uint32_t, bool) { dispatch_semaphore_signal(done); });
        const bool completed = dispatch_semaphore_wait(done,
            dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC)) == 0;
        check(completed, "Scoped scan completes");
        // On failure drain the service before releasing callbacks' semaphore.
        if (!completed) service.shutdown();
        dispatch_release(done);
    };
    {
        ServiceEngine service(config);
        waitForScan(service);
        const auto engine = service.safeEngine();
        const auto originalRecordCount = engine->recordCount();
        const auto stableIndex = engine->indexForPath(root + "/stable.txt");
        waitForScan(service);
        check(engine->recordCount() == originalRecordCount, "Unchanged rescan adds no tombstones or duplicate records");
        check(engine->indexForPath(root + "/stable.txt") == stableIndex, "Unchanged records retain stable IDs");
        check(service.safeEngine() == engine, "Manual rescan retains the engine attached to persistence");

        // Deterministically simulate an ejected/unavailable scan root.
        fs::rename(base / "data", base / "offline");
        waitForScan(service);
        check(!engine->query("retained.txt").empty(), "Unavailable volume retains cached descendants");
        check(engine->liveRecordCount() == originalRecordCount, "Unavailable scan root cannot shrink the database");
        const auto metadata = service.safePersistence()->loadedMetadata();
        const auto retries = metadata.extra.find("pending_reconcile_paths");
        check(retries != metadata.extra.end() && retries->second.find(root) != std::string::npos,
              "Unreadable roots are durably saved as scoped retry work");
        check(metadata.lastEventId > 0, "Partial scans preserve retry work with a resumable journal cursor");
        fs::rename(base / "offline", base / "data");
        fs::remove(base / "data" / "obsolete.txt");
        std::ofstream(base / "data" / "new.txt") << "new";
        waitForScan(service);
        check(engine->query("obsolete.txt").empty(), "Successful reconciliation removes genuinely deleted files");
        check(!engine->query("new.txt").empty(), "Successful reconciliation inserts new files");
        check(engine->indexForPath(root + "/stable.txt") == stableIndex, "Unchanged IDs survive an offline/reconnect cycle");
        const auto recovered = service.safePersistence()->loadedMetadata();
        check(recovered.extra.at("pending_reconcile_paths").empty(), "Successful retry clears its durable pending state");
        config.enablePinyinInitials = false;
        config.enablePathTrigramIndex = false;
        service.updateConfig(config);
        waitForScan(service);
        check(service.safeEngine() != engine, "Changed search-index options rebuild their engine");
        check(!service.safeEngine()->query("stable.txt").empty() && !service.safeEngine()->query("new.txt").empty(),
              "Option changes retain existing searchable records");
        service.shutdown();
    }
    // Verify manual rescans updated the persistent engine, not a detached replacement.
    {
        ServiceEngine service(config);
        auto done = dispatch_semaphore_create(0);
        bool full = true;
        service.startIncremental([&](uint32_t, bool didFullScan) {
            full = didFullScan;
            dispatch_semaphore_signal(done);
        });
        check(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC)) == 0,
              "Persisted index loads after reconnect");
        check(!full, "Reopening uses the cached database immediately");
        check(!service.safeEngine()->query("new.txt").empty(), "Reconciled additions survive restart");
        check(service.safeEngine()->query("obsolete.txt").empty(), "Reconciled deletions survive restart");
        service.shutdown();
        dispatch_release(done);
    }
    // Teardown must join cancelled scan blocks before they can access released state.
    for (int attempt = 0; attempt < 3; ++attempt) {
        ServiceEngine service(config);
        service.startFullScan(nullptr);
        service.shutdown();
        check(!service.isScanning(), "Shutdown drains/cancels an in-flight scan");
    }
    runStartupReconciliationRegression(base);
    fs::remove_all(base);
}
