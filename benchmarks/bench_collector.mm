// Compile through bench_collector.py. One process per sample. Keep the original
// launch fixture and callback endpoints shared with the standalone benchmark.
#include <future>
#include <libproc.h>
#include <vector>
#include <random>
#include <string>
#include <iostream>
#include <stdexcept>
#include <sys/resource.h>
#include <unistd.h>

#if defined(ME_COLLECTOR_METRICS) && __has_include("CollectorMetrics.h")
#include "CollectorMetrics.h"
static void resetCounters() { me::collectorReset(); }
static void reportCounters(const char* prefix) { me::collectorPrint(prefix); }
#else
static void resetCounters() {}
static void reportCounters(const char*) {}
#endif

static void reportResources(const std::string& prefix) {
    struct rusage usage{};
    struct rusage_info_v4 info{};
    struct proc_taskinfo task{};
    if (getrusage(RUSAGE_SELF, &usage) ||
        proc_pid_rusage(getpid(), RUSAGE_INFO_V4, reinterpret_cast<rusage_info_t*>(&info)) ||
        proc_pidinfo(getpid(), PROC_PIDTASKINFO, 0, &task, sizeof(task)) != sizeof(task))
        throw std::runtime_error("Cannot read process resources");
    int fds = proc_pidinfo(getpid(), PROC_PIDLISTFDS, 0, nullptr, 0);
    if (fds <= 0) throw std::runtime_error("Cannot read descriptor count");
    std::vector<proc_fdinfo> descriptors(fds / sizeof(proc_fdinfo) + 16);
    fds = proc_pidinfo(getpid(), PROC_PIDLISTFDS, 0, descriptors.data(),
                       descriptors.size() * sizeof(proc_fdinfo));
    if (fds <= 0) throw std::runtime_error("Cannot enumerate descriptors");
    // ri_user_time and ri_system_time are machine ticks on Apple Silicon.
    // getrusage reports timeval independently of the host timebase.
    const double cpuMs = (usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) * 1000.0 +
                         (usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1000.0;
    std::cout << prefix << "_peak_mib=" << usage.ru_maxrss / 1048576.0 << '\n'
              << prefix << "_rss_mib=" << info.ri_resident_size / 1048576.0 << '\n'
              << prefix << "_cpu_ms=" << cpuMs << '\n'
              << prefix << "_read_bytes=" << info.ri_diskio_bytesread << '\n'
              << prefix << "_write_bytes=" << info.ri_diskio_byteswritten << '\n'
              << prefix << "_threads=" << task.pti_threadnum << '\n'
              << prefix << "_fds=" << fds / sizeof(proc_fdinfo) << '\n';
}

#define ME_COLLECTOR_DRIVER
#include "bench_local_startup.mm"

static constexpr size_t kRows = 21000;
static constexpr size_t kLarge = 1000000;
static constexpr size_t kFiles = 20000;

template<class F> static void measure(const std::string& name, F fn) {
    resetCounters();
    const auto start = Clock::now();
    fn();
    const auto ms = elapsed(start);
    std::cout << name << "_ms=" << ms << '\n';
    reportCounters(name.c_str());
}

static void firstBuild(ServiceConfig config, unsigned rotation) {
    me::Logger::instance().init(config.cachePath + "-logs", me::LogLevel::Info);
    config.contentIndexingEnabled = true;
    config.excludedPatterns = {".git", ".svn", ".hg", "node_modules", "Pods", ".build",
                               "DerivedData", "__pycache__", ".pytest_cache", ".DS_Store",
                               "*.tmp", "*.temp", "*.cache", "*.download"};
    std::promise<double> ready, done;
    auto cached = ready.get_future();
    auto complete = done.get_future();
    Clock::time_point start;
    ServiceEngine service(config);
    resetCounters();
    start = Clock::now();
    service.onContentIndexComplete = [&](uint32_t n) {
        require(n == 0, "Unexpected content count");
        done.set_value(elapsed(start));
    };
    service.startIncremental([&](uint32_t n, bool full) {
        require(n == kRows && full, "Unexpected launch records");
        ready.set_value(elapsed(start));
    });
    require(complete.wait_for(std::chrono::seconds(60)) == std::future_status::ready &&
            cached.wait_for(std::chrono::seconds(1)) == std::future_status::ready, "Launch timeout");
    const double readyMs = cached.get(), doneMs = complete.get();
    require(doneMs >= readyMs, "Unexpected callback order");
    reportResources("first");
    reportCounters("first");
    auto engine = service.safeEngine();
    measure("shutdown", [&] { service.shutdown(); });
    require(!engine->isPhase2Pending() && engine->liveRecordCount() == kRows &&
            engine->query("hyjy", 0).size() == 6667 && engine->query("会议纪要", 0).size() == 6667 &&
            fs::exists(config.cachePath + "/index.v6"), "Initial index invalid");
    std::cout << "first_ready_ms=" << readyMs << "\nempty_content_ms=" << doneMs - readyMs
              << "\nfirst_all_ms=" << doneMs << '\n';
    std::vector<unsigned> threads{1, 2, 4, 8, 16};
    std::rotate(threads.begin(), threads.begin() + rotation % threads.size(), threads.end());
    for (auto count : threads) {
        auto options = service.scanConfig();
        options.maxThreads = count;
        DirectoryScanner scanner;
        std::vector<FileRecord> rows;
        measure("scan_" + std::to_string(count), [&] { scanner.scan(config.scanRoots, options); });
        measure("take_" + std::to_string(count), [&] { rows = scanner.takeResults(); });
        require(rows.size() == kRows && scanner.failedPaths().empty() &&
                scanner.getStats().fileCount.load() == kFiles, "Scan incomplete");
    }
}

static std::vector<FileRecord> corpus(const std::string& base, size_t n) {
    require(n >= kRows && n <= kLarge, "Size must be 21000..1000000");
    DirectoryScanner scanner;
    scanner.scan(std::vector<std::string>{base}, ScanConfig{});
    auto rows = scanner.takeResults();
    require(rows.size() == kRows && scanner.failedPaths().empty(), "Scan incomplete");
    // Stable input order for tied results and exact ID comparisons across A/B.
    std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
        return std::tie(a.path, a.name) < std::tie(b.path, b.name);
    });
    rows.reserve(n);
    for (size_t i = kRows; i < n; ++i) {
        rows.push_back({"binary-" + std::to_string(i) + ".dat",
                        base + "/unrelated-" + std::to_string(i / 50),
                        1, 128, 1700000000, 1700000000, 1700000000, i, 1});
    }
    return rows;
}

static void makeTemplates(const fs::path& fixture, const std::set<std::string>& suites) {
    auto data = (fixture / "data").string();
    if (suites.contains("recovery") || suites.contains("queries")) {
        SearchEngine engine;
        engine.loadRecords(corpus(data, kLarge));
        IndexMetadata meta;
        meta.lastEventId = 1;
        require(FlatIndexWriter((fixture / "large.v6").string()).fullRewrite(engine, meta),
                "Cannot prepare large snapshot");
    }
    if (suites.contains("density")) {
        const auto records = corpus(data, kRows);
        std::vector<size_t> ids;
        for (size_t i = 0; i < records.size(); ++i)
            if (records[i].type == 1) ids.push_back(i);
        require(ids.size() == kFiles, "Missing regular files");
        std::mt19937 random(1553);
        std::shuffle(ids.begin(), ids.end(), random);
        for (auto rate : {0, 1, 10, 100, 250, 500, 1000}) {
            auto subset = records;
            for (size_t i = 0; i < kFiles * rate / 1000; ++i) ++subset[ids[i]].size;
            SearchEngine engine(SearchEngineOptions::compressedMemoryMode());
            engine.loadRecords(std::move(subset));
            const auto dir = fixture / ("density-" + std::to_string(rate));
            require(fs::create_directory(dir) &&
                    FlatIndexWriter((dir / "index.v6").string()).fullRewrite(engine, IndexMetadata{}),
                    "Cannot prepare density snapshot");
        }
    }
}

static void scoped(const ServiceConfig& config, size_t n, const std::vector<int>& counts) {
    ServiceEngine service(config);
    auto engine = service.safeEngine();
    const auto& base = config.scanRoots.front();
    auto rows = corpus(base, n);
    measure("initial_load", [&] { engine->loadRecords(std::move(rows)); });
    require(engine->liveRecordCount() == n && !engine->isPhase2Pending(), "Incomplete index");
    reportResources("loaded");
    std::vector<FileSystemWatcher::Event> events;
    std::vector<std::string> probes;
    const char* titles[] = {"会议纪要", "项目报告", "照片"};
    for (int i = 0; i < *std::max_element(counts.begin(), counts.end()); ++i) {
        auto dir = base + "/project-document-archive-" + std::to_string(i);
        events.push_back({dir, kFSEventStreamEventFlagItemIsDir | kFSEventStreamEventFlagItemRenamed,
                          static_cast<uint64_t>(i + 1)});
        for (int j = i * 20; j < i * 20 + 20; ++j) {
            probes.push_back(dir + "/" + titles[j % 3] + "-document-" + std::to_string(j) + ".txt");
        }
    }
    std::vector<uint32_t> ids;
    auto verify = [&](bool stable) {
        require(engine->liveRecordCount() == n && service.retryPaths().empty(), "Incomplete repair");
        for (size_t i = 0; i < probes.size(); ++i) {
            auto id = engine->indexForPath(probes[i]);
            require(id != UINT32_MAX && engine->getRecord(id).size == 10, "Missing file");
            if (stable && i < ids.size()) require(id == ids[i], "Unchanged file ID changed");
            if (i >= ids.size()) ids.push_back(id);
        }
    };
    verify(true);
    for (int count : counts) {
        std::vector<FileSystemWatcher::Event> batch(events.begin(), events.begin() + count);
        const auto key = count == 1 ? "single" : "live" + std::to_string(count);
        measure(key, [&] { require(service.applyFSEvents(batch, engine), "Event apply failed"); });
        require(engine->recordCount() == n, "Unchanged batch created tombstones");
        verify(true);
        if (count == 16) {
            measure("group16", [&] {
                std::vector<std::string> paths;
                require(service.applyFSEvents(batch, engine, true, &paths), "Event replay failed");
                paths = minimizeRescanPaths(std::move(paths));
                require(paths.size() == 16 && service.reconcileRoots(paths, engine), "Repair failed");
            });
            verify(true);
        }
    }
    measure("prefix_miss", [&] {
        require(engine->removeByPathPrefix(base + "/missing-directory") == 0, "Unexpected deletion");
    });
    measure("rare", [&] { require(engine->query("document-19999.txt", 100).size() == 1, "Rare query"); });
    measure("common", [&] { require(engine->query("会议纪要", 100).size() == 100, "Common query"); });
    verify(true);
    reportResources("scoped");
    for (int count : counts) {
        std::vector<FileSystemWatcher::Event> batch(events.begin(), events.begin() + count);
        for (int i = 0; i < count; ++i)
            require(engine->removeByPath(probes[i * 20]), "Missing removal");
        require(engine->liveRecordCount() == n - count, "Removal count");
        measure("restore" + std::to_string(count), [&] {
            require(service.applyFSEvents(batch, engine), "Missing-file event apply failed");
        });
        verify(false);
    }
    require(engine->query("hyjy", 0).size() == 6667, "Missing pinyin");
    measure("prefix_hit", [&] {
        require(engine->removeByPathPrefix(events.front().path) == 21, "Wrong prefix removal");
    });
    require(engine->liveRecordCount() == n - 21, "Wrong prefix count");
    for (size_t i = 0; i < probes.size(); ++i)
        require((engine->indexForPath(probes[i]) == UINT32_MAX) == (i < 20), "Prefix boundary");
    service.shutdown();
}

static std::vector<uint32_t> timedQuery(const SearchEngine& engine, const std::string& label,
                                        const std::string& text, uint32_t limit, bool trigram = true) {
    QueryTimingInfo timing;
    std::vector<uint32_t> ids;
    measure(label, [&] { ids = engine.query(text, limit, trigram, timing); });
    std::cout << label << "_lock_wait_ms=" << timing.lockWaitMs << '\n'
              << label << "_lock_held_ms=" << timing.lockHeldMs << '\n'
              << label << "_trigram_ms=" << timing.trigramMs << '\n'
              << label << "_sort_ms=" << timing.sortMs << '\n'
              << label << "_candidates=" << timing.candidates << '\n'
              << label << "_results=" << ids.size() << '\n'
              << label << "_ids=";
    for (auto id : ids) std::cout << id << ',';
    std::cout << '\n';
    return ids;
}

static void recovery(const fs::path& fixture, const fs::path& cache, bool querySet) {
    require(fs::create_directory(cache), "Existing cache");
    const auto prefix = (cache / "index").string();
    require(fs::copy_file(fixture / "large.v6", prefix + ".v6"), "Copy snapshot");
    // Disk counters include fixture copy. Log a reference before the timed load.
    reportResources("prepared");
    std::cout << "base_bytes=" << fs::file_size(prefix + ".v6") << '\n';
    const auto path = (fixture / "data/unrelated-19999/binary-999999.dat").string();
    for (uint64_t pass = 1; pass <= 2; ++pass) {
        auto engine = std::make_shared<SearchEngine>();
        IndexPersistence store(engine, prefix + ".bin", prefix + ".wal", prefix + ".pages",
                               prefix + ".ptable", prefix + ".v6");
        uint64_t cursor;
        measure(pass == 1 ? "load" : "reopen", [&] { cursor = store.load(); });
        require(cursor == pass && engine->isPhase2Pending() && engine->liveRecordCount() == kLarge,
                "Invalid restored cursor/count/phase");
        auto id = engine->indexForPath(path);
        require(id != UINT32_MAX, "Missing large fixture file");
        auto rec = engine->getRecord(id);
        require(rec.size == 127 + pass, "Update was lost on reload");
        if (pass == 2) break;
        reportResources("loaded");
        const auto before = timedQuery(*engine, "unindexed", "document-19999.txt", 100);
        require(before.size() == 1, "Rare query before indexing");
        measure("phase2", [&] { engine->completePhase2(); });
        require(!engine->isPhase2Pending(), "Secondary indices incomplete");
        const auto after = timedQuery(*engine, "indexed", "document-19999.txt", 100);
        require(before == after && engine->query("hyjy", 0).size() == 6667, "Index mismatch");
        reportResources("ready");
        if (querySet) {
            std::ifstream input(fixture / "queries.txt");
            std::string query;
            unsigned index = 0;
            bool useTrigram;
            while (input >> useTrigram && input.get() == ' ' && std::getline(input, query))
                timedQuery(*engine, "q" + std::to_string(index++), query, 100, useTrigram);
            require(input.eof() && index > 0, "Missing queries");
            std::cout << "queries=" << index << '\n';
            return;
        }
        require(timedQuery(*engine, "short", "bi", 100).size() == 100, "Short result count");
        require(timedQuery(*engine, "wide", "binary", 10000).size() == 10000, "Wide result count");
        size_t bytes = 0;
        measure("memory_stats", [&] { bytes = engine->memoryBreakdown().pathIdxToRecordsBytes; });
        std::cout << "directory_map_bytes=" << bytes << '\n';
        store.attachWAL();
        ++rec.size;
        measure("one_update", [&] { engine->updateByPath(path, std::move(rec)); });
        std::cout << "wal_bytes=" << fs::file_size(prefix + ".wal") << '\n';
        require(fs::file_size(prefix + ".wal") > 8, "No WAL entry");
        measure("force", [&] { store.flush(pass + 1, true); });
        std::cout << "snapshot_bytes=" << fs::file_size(prefix + ".v6") << '\n';
        require(fs::file_size(prefix + ".wal") == 8 && store.loadedMetadata().lastEventId == pass + 1,
                "Invalid snapshot cursor or WAL");
        reportResources("saved");
    }
}

int main(int argc, char** argv) {
    try {
        std::cout << std::fixed << std::setprecision(6);
        require(argc >= 4, "Use bench_collector.py");
        const std::string suite = argv[1];
        const fs::path dir = fs::canonical(argv[2]);
        const fs::path root = suite == "prepare" ? dir : dir.parent_path();
        const auto relative = root.lexically_relative(fs::current_path() / ".tmp");
        require(!relative.empty() && *relative.begin() != ".." && relative != ".", "Use a .tmp task directory");
        if (suite == "prepare") {
            makeTemplates(prepare(kFiles, root), {argv + 3, argv + argc});
            return 0;
        }
        require(argc >= 5 && validateFixture(dir, root) == kFiles, "Wrong fixture");
        const std::string label = argv[3];
        require(!label.empty() && label.find_first_not_of("0123456789-AB") == std::string::npos,
                "Invalid label");
        ServiceConfig config;
        config.scanRoots = {(dir / "data").string()};
        config.cachePath = (dir / ("cache-" + label)).string();
        require(!fs::exists(config.cachePath), "Existing sample");
        config.realtimeMonitoring = config.contentIndexingEnabled = config.automaticMaintenanceEnabled = false;
        if (suite == "first") {
            firstBuild(config, std::stoul(argv[4]));
        } else if (suite == "startup" || suite == "density") {
            require(suite == "startup" || argc == 6, "Missing change rate");
            run(dir, label, root, suite == "startup" ? "template" :
                "density-" + std::to_string(std::stoul(argv[5])));
            reportResources("process");
            return 0;
        } else if (suite == "scoped") {
            require(argc >= 7, "Missing size or root count");
            std::vector<int> counts;
            for (int i = 6; i < argc; ++i) {
                const int count = std::stoi(argv[i]);
                require(count > 0 && count <= 1000, "Invalid number of roots");
                counts.push_back(count);
            }
            scoped(config, std::stoul(argv[5]), counts);
        } else if (suite == "recovery" || suite == "queries") {
            recovery(dir, config.cachePath, suite == "queries");
        } else {
            throw std::runtime_error("Invalid suite");
        }
        reportResources("process");
        std::cout << "checks_passed=1\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
