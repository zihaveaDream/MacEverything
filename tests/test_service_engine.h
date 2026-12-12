#pragma once
// Part 40: ServiceEngine unit tests
// Verifies ServiceEngine construction, full scan on a tmpdir, query, and shutdown.

// ServiceEngine.h is included via test_all.cpp
#include <fstream>

static bool runPart40() {
    std::cout << "\n=== Part 40: ServiceEngine unit tests ===\n";
    bool allOk = true;

    // Create a tmpdir with some test files
    auto tmpBase = fs::temp_directory_path() / "maceverything_test_se";
    fs::remove_all(tmpBase);
    fs::create_directories(tmpBase / "subdir");

    // Create test files
    { std::ofstream f(tmpBase / "hello.txt"); f << "hello world"; }
    { std::ofstream f(tmpBase / "test.cpp"); f << "int main() {}"; }
    { std::ofstream f(tmpBase / "subdir" / "nested.log"); f << "log entry"; }

    std::string cachePath = (tmpBase / "cache").string();
    fs::create_directories(cachePath);

    // Test 1: Construction
    {
        ServiceConfig config;
        config.scanRoot = tmpBase.string();
        config.cachePath = cachePath;
        config.logPath = (tmpBase / "logs").string();

        auto engine = std::make_unique<ServiceEngine>(config);
        check(engine != nullptr, "ServiceEngine construction succeeds");

        check(engine->recordCount() == 0, "Initial recordCount is 0");
        check(!engine->isScanning(), "Not scanning initially");
        check(!engine->isMonitoring(), "Not monitoring initially");
    }

    // Test 2: Full scan on tmpdir
    {
        ServiceConfig config;
        config.scanRoot = tmpBase.string();
        config.cachePath = cachePath;
        config.logPath = (tmpBase / "logs").string();

        auto se = std::make_unique<ServiceEngine>(config);
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        uint32_t finalCount = 0;
        bool didFullScan = false;

        se->startFullScan([&](uint32_t count, bool fullScan) {
            finalCount = count;
            didFullScan = fullScan;
            dispatch_semaphore_signal(sem);
        });

        long result = dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC));
        check(result == 0, "Full scan completed within timeout");
        check(didFullScan, "Reported as full scan");
        // Should have at least: hello.txt, test.cpp, subdir, nested.log, tmpdir itself
        check(finalCount >= 4, "Found at least 4 records");

        // Test 3: Query on scanned data
        auto searchEngine = se->safeEngine();
        check(searchEngine != nullptr, "safeEngine returns non-null after scan");

        if (searchEngine) {
            auto indices = searchEngine->query("hello", 10);
            check(!indices.empty(), "Query 'hello' finds hello.txt");

            auto indices2 = searchEngine->query("nested", 10);
            check(!indices2.empty(), "Query 'nested' finds nested.log");

            auto indices3 = searchEngine->query("nonexistent_xyz", 10);
            check(indices3.empty(), "Query 'nonexistent_xyz' returns empty");
        }

        // Test 4: State queries
        check(!se->isScanning(), "Not scanning after scan completion");
        check(se->liveRecordCount() == finalCount, "liveRecordCount matches finalCount");

        // Test 5: Shutdown
        se->shutdown();
        check(!se->isScanning(), "Not scanning after shutdown");
    }

    // Test 6: Incremental load (cold start = full scan fallback)
    {
        // Use a fresh cache so there's no cached index
        std::string freshCache = (tmpBase / "cache_incr").string();
        fs::create_directories(freshCache);

        ServiceConfig config;
        config.scanRoot = tmpBase.string();
        config.cachePath = freshCache;
        config.logPath = (tmpBase / "logs").string();

        auto se = std::make_unique<ServiceEngine>(config);
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        uint32_t finalCount = 0;

        se->startIncremental([&](uint32_t count, bool) {
            finalCount = count;
            dispatch_semaphore_signal(sem);
        });

        long result = dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC));
        check(result == 0, "Incremental (cold) completed within timeout");
        check(finalCount >= 4, "Incremental found at least 4 records");

        se->shutdown();
    }

    // Empty first launch, opt-in, stable-ID revalidation and scope changes.
    {
        const auto root = tmpBase / "content-root";
        const auto cache = tmpBase / "content-cache";
        fs::create_directories(root / "excluded");
        { std::ofstream(root / "Makefile") << "target: build"; }
        { std::ofstream(root / "story.txt") << "alpha original"; }
        { std::ofstream(root / "excluded/skip.txt") << "alpha excluded"; }
        { std::ofstream(root / "binary.txt").write("a\0b", 3); }
        { std::ofstream(root / "large.txt") << std::string(256, 'z'); }
        { std::ofstream(root / "empty.txt"); }
        ServiceConfig cfg;
        cfg.scanRoots = {root.string()};
        cfg.cachePath = cache.string();
        cfg.contentExcludedPaths = {(root / "excluded").string()};
        cfg.automaticMaintenanceEnabled = cfg.realtimeMonitoring = false;
        std::atomic<uint32_t> completions{0}, count{0};
        auto run = [&](auto operation, uint32_t expected) {
            const auto prior = completions.load();
            operation();
            auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (completions == prior && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            check(completions == prior + 1 && count == expected,
                  "Content startup completes once with the expected count");
        };
        auto done = [&](uint32_t n) { count = n; ++completions; };
        {
            ServiceEngine service(cfg);
            service.onContentIndexComplete = done;
            run([&]{ service.startIncremental(nullptr); }, 0);
            check(!service.safeContentPersistence() && !fs::exists(cache / "content_index.wal"),
                  "Fresh empty extensions skip persistence and file enumeration");
            service.safeContentIndex()->setExtensions({"txt", "Makefile"});
            service.safeContentIndex()->setMaxFileSize(64);
            run([&]{ service.rebuildContentIndex(); }, 2);
            check(service.safeContentIndex()->query("alpha").size() == 1 &&
                  service.safeContentIndex()->query("target").size() == 1 &&
                  fs::exists(cache / "content_index.wal"), "Opt-in indexes text and extensionless files only in scope");
            service.shutdown();
        }
        const auto oldTime = fs::last_write_time(root / "story.txt");
        { std::ofstream(root / "story.txt") << "bravo original"; }
        fs::last_write_time(root / "story.txt", oldTime);
        { std::ofstream(root / "added.txt") << "delta fresh"; }
        {
            ServiceEngine service(cfg);
            service.safeContentIndex()->setExtensions({"txt", "Makefile"});
            service.safeContentIndex()->setMaxFileSize(64);
            service.onContentIndexComplete = done;
            run([&]{ service.startFullScan(nullptr); }, 3);
            auto index = service.safeContentIndex();
            check(index->query("alpha").empty() && index->query("bravo").size() == 1 &&
                  index->query("delta").size() == 1, "Restart restores same-second changes and new file IDs");
            index->setExtensions({});
            run([&]{ service.rebuildContentIndex(); }, 0);
            check(service.safeContentIndex()->query("bravo").empty(), "Removed extensions prune old content");
            service.shutdown();
        }
        {
            ServiceEngine service(cfg);
            service.onContentIndexComplete = done;
            run([&]{ service.startFullScan(nullptr); }, 0);
            check(service.safeContentIndex()->indexedFileCount() == 0, "A cleared configuration survives reopening");
            service.shutdown();
        }
    }

    // Clean up
    fs::remove_all(tmpBase);

    return allOk;
}
