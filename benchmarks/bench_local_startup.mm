// Bounded, standalone ServiceEngine startup benchmark; see bench_local_startup.md.
#include "ServiceEngine.h"
#include "FlatIndexWriter.h"
#include "Logger.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <sys/resource.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <thread>
#include <unistd.h>

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
static constexpr size_t kFilesPerDirectory = 20;
static constexpr const char* kMarker = "maceverything-local-startup-v1";
static double elapsed(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}
static void require(bool value, const std::string& message) {
    if (!value) throw std::runtime_error(message);
}
static FileRecord fromDisk(const fs::path& path) {
    struct stat st {};
    require(lstat(path.c_str(), &st) == 0, "Unable to stat fixture: " + path.string());
    FileRecord record;
    record.name = path.filename().string();
    record.path = path.parent_path().string();
    record.type = S_ISDIR(st.st_mode) ? 2 : 1;
    record.size = record.type == 2 ? 0 : st.st_size;
    record.modTime = st.st_mtimespec.tv_sec;
    record.birthTime = st.st_birthtimespec.tv_sec;
    record.accessTime = st.st_atimespec.tv_sec;
    record.inode = st.st_ino;
    record.devId = st.st_dev;
    return record;
}
static size_t validateFixture(const fs::path& base, const fs::path& root = "/private/tmp") {
    require(base.parent_path() == root &&
            base.filename().string().starts_with("maceverything-local-startup-"),
            "Fixture must be created by this benchmark under the selected root");
    require(!fs::is_symlink(base), "Fixture must not be a symlink");
    std::ifstream marker(base / "fixture.txt");
    std::string magic;
    size_t files = 0;
    marker >> magic >> files;
    require(magic == kMarker && files >= 1000 && files <= 50000, "Invalid benchmark fixture marker");
    return files;
}
struct Artifact {
    uint64_t bytes;
    int64_t seconds;
    long nanoseconds;
    uint64_t hash;
    bool operator==(const Artifact&) const = default;
};
static Artifact inspect(const fs::path& path) {
    struct stat st {};
    require(stat(path.c_str(), &st) == 0, "Missing artifact: " + path.string());
    std::ifstream input(path, std::ios::binary);
    uint64_t hash = 14695981039346656037ULL;
    char buffer[65536];
    while (input.read(buffer, sizeof(buffer)) || input.gcount()) {
        for (std::streamsize i = 0; i < input.gcount(); ++i) {
            hash ^= static_cast<unsigned char>(buffer[i]);
            hash *= 1099511628211ULL;
        }
    }
    return {static_cast<uint64_t>(st.st_size), st.st_mtimespec.tv_sec, st.st_mtimespec.tv_nsec, hash};
}
static fs::path prepare(size_t files, const fs::path& root = "/private/tmp") {
    require(files >= 1000 && files <= 50000, "File count must be between 1,000 and 50,000");
    auto pattern = (root / "maceverything-local-startup-XXXXXX").string();
    const auto created = mkdtemp(pattern.data());
    require(created != nullptr, "Unable to create fixture");
    const fs::path base(created);
    fs::create_directory(base / "data");
    fs::create_directory(base / "template");
    { std::ofstream marker(base / "fixture.txt"); marker << kMarker << '\n' << files << '\n'; }
    const auto start = Clock::now();
    const char* titles[] = {"会议纪要", "项目报告", "照片"};
    for (size_t i = 0; i < files; ++i) {
        const auto directory = base / "data" / ("project-document-archive-" + std::to_string(i / kFilesPerDirectory));
        if (i % kFilesPerDirectory == 0) fs::create_directory(directory);
        const auto path = directory / (std::string(titles[i % 3]) + "-document-" + std::to_string(i) + ".txt");
        { std::ofstream file(path); require(bool(file << "benchmark\n"), "Unable to create fixture file"); }
        // The old scanner interchanged these fields. Ensure every file needs repair.
        struct timespec times[2] = {{1700000000 + static_cast<time_t>(i % 1000), 0},
                                   {1710000000 + static_cast<time_t>(i % 1000), 0}};
        require(utimensat(AT_FDCWD, path.c_str(), times, 0) == 0, "Unable to set fixture times");
    }
    std::vector<FileRecord> records;
    for (const auto& entry : fs::recursive_directory_iterator(base / "data")) {
        auto record = fromDisk(entry.path());
        if (record.type == 1) std::swap(record.modTime, record.accessTime);
        records.push_back(std::move(record));
    }
    std::sort(records.begin(), records.end(), [](const auto& a, const auto& b) {
        return std::tie(a.path, a.name) < std::tie(b.path, b.name);
    });
    SearchEngine engine(SearchEngineOptions::compressedMemoryMode());
    engine.loadRecords(std::move(records));
    IndexMetadata metadata;
    metadata.lastEventId = 0;
    require(FlatIndexWriter((base / "template/index.v6").string()).fullRewrite(engine, metadata),
            "Unable to write legacy-metadata fixture cache");
    std::cout << "fixture=" << base.string() << '\n'
              << "files=" << files << '\n'
              << "records=" << engine.liveRecordCount() << '\n'
              << "fixture_generation_ms=" << elapsed(start) << '\n';
    return base;
}
struct Sample {
    double cachedReadyMs = 0;
    double firstQueryMs = 0;
    double firstQueryReadyMs = 0;
    double syncMs = 0;
    double allReadyMs = 0;
    uint32_t records = 0;
    uint32_t liveRecords = 0;
    uint32_t verifiedFiles = 0;
    size_t pinyinResults = 0;
    bool didFullScan = false;
};
static Sample startAndMeasure(const ServiceConfig& config, size_t files, [[maybe_unused]] const char* prefix) {
#ifdef ME_COLLECTOR_DRIVER
    resetCounters();
#endif
    ServiceEngine service(config);
    Sample sample;
    std::atomic<bool> ready {false};
    const auto start = Clock::now();
    service.startIncremental([&](uint32_t, bool didFullScan) {
        sample.cachedReadyMs = elapsed(start);
        sample.didFullScan = didFullScan;
        auto engine = service.safeEngine();
        const auto queryStart = Clock::now();
        const auto hits = engine->query("会议纪要", 20);
        sample.firstQueryMs = elapsed(queryStart);
        sample.firstQueryReadyMs = elapsed(start);
        if (hits.empty()) sample.firstQueryMs = -1;
        ready.store(true, std::memory_order_release);
    });
    const auto deadline = start + std::chrono::seconds(180);
    while (!ready.load(std::memory_order_acquire)) {
        require(Clock::now() < deadline, "Cached startup callback timed out");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    require(!sample.didFullScan && sample.firstQueryMs >= 0, "Cached startup/search failed");
    auto engine = service.safeEngine();
    bool sawSyncEnd = false;
    for (;;) {
        if (!service.isSyncing() && !sawSyncEnd) {
            sample.syncMs = elapsed(start);
            sawSyncEnd = true;
        }
        if (sawSyncEnd && !engine->isPhase2Pending()) break;
        require(Clock::now() < deadline, "Sync or Phase 2 exceeded the 180-second benchmark limit");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    sample.allReadyMs = elapsed(start);
#ifdef ME_COLLECTOR_DRIVER
    reportResources(prefix);
    reportCounters(prefix);
#endif
    // Join all startup work; no Phase 2 work can be hidden by early teardown.
#ifdef ME_COLLECTOR_DRIVER
    const auto shutdownStart = Clock::now();
#endif
    service.shutdown();
#ifdef ME_COLLECTOR_DRIVER
    std::cout << prefix << "_shutdown_ms=" << elapsed(shutdownStart) << '\n';
#endif
    sample.records = engine->recordCount();
    sample.liveRecords = engine->liveRecordCount();
    sample.pinyinResults = engine->query("hyjy", 0).size();
    const auto expected = files + (files + kFilesPerDirectory - 1) / kFilesPerDirectory;
    require(sample.liveRecords == expected, "Unexpected live record count");
    require(sample.pinyinResults == (files + 2) / 3, "Completed pinyin index has incorrect results");
    for (uint32_t i = 0; i < sample.records; ++i) {
        const auto record = engine->getRecord(i);
        if (record.type != 1) continue;
        const auto disk = fromDisk(fs::path(record.path) / record.name);
        require(record.modTime == disk.modTime && record.accessTime == disk.accessTime &&
                record.birthTime == disk.birthTime && record.inode == disk.inode &&
                record.devId == disk.devId && record.size == disk.size,
                "Reconciled metadata differs from lstat");
        ++sample.verifiedFiles;
    }
    require(sample.verifiedFiles == files, "Some fixture files disappeared or were duplicated");
    return sample;
}
static void forceZeroCursor(const fs::path& cache) {
    auto engine = std::make_shared<SearchEngine>(SearchEngineOptions::compressedMemoryMode());
    const auto base = (cache / "index").string();
    IndexPersistence persistence(engine, base + ".bin", base + ".wal", base + ".pages", base + ".ptable", base + ".v6");
    persistence.load();
    persistence.attachWAL();
    persistence.flush(0, true);
    require(persistence.loadedMetadata().lastEventId == 0, "Unable to persist zero cursor");
}
static void printSample(const char* prefix, const Sample& sample) {
    std::cout << prefix << "cached_ready_ms=" << sample.cachedReadyMs << '\n'
              << prefix << "first_query_ms=" << sample.firstQueryMs << '\n'
              << prefix << "first_query_ready_ms=" << sample.firstQueryReadyMs << '\n'
              << prefix << "sync_ms=" << sample.syncMs << '\n'
              << prefix << "all_ready_ms=" << sample.allReadyMs << '\n'
              << prefix << "records=" << sample.records << '\n'
              << prefix << "live_records=" << sample.liveRecords << '\n'
              << prefix << "verified_files=" << sample.verifiedFiles << '\n'
              << prefix << "pinyin_results=" << sample.pinyinResults << '\n';
}
static void run(const fs::path& base, const std::string& label,
                const fs::path& root = "/private/tmp", const std::string& source = "template") {
    const auto files = validateFixture(base, root);
    require(!label.empty() && label.size() < 60 &&
            label.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") == std::string::npos,
            "Use a simple unique label containing letters, numbers, hyphens or underscores");
    const auto cache = base / ("cache-" + label);
    require(!fs::exists(cache), "Sample label already exists; use a new label");
    fs::copy(base / source, cache, fs::copy_options::recursive);
    me::Logger::instance().init((base / ("logs-" + label)).string(), me::LogLevel::Info);
    ServiceConfig config;
    config.scanRoots = {(base / "data").string()};
    config.cachePath = cache.string();
    config.realtimeMonitoring = false;
    config.contentIndexingEnabled = false;
    config.automaticMaintenanceEnabled = false;
    const auto repair = startAndMeasure(config, files, "repair");
    const auto snapshotBefore = inspect(cache / "index.v6");
    const auto walBefore = inspect(cache / "index.wal");
    // A cursor-only checkpoint forces the same reconciliation path on the restart.
    // It does not replace or change index.v6 or the empty WAL.
    forceZeroCursor(cache);
    const auto unchanged = startAndMeasure(config, files, "unchanged");
    const auto snapshotAfter = inspect(cache / "index.v6");
    const auto walAfter = inspect(cache / "index.wal");
    const bool correct = snapshotBefore == snapshotAfter && walBefore.bytes == walAfter.bytes &&
        walBefore.hash == walAfter.hash && repair.records == unchanged.records &&
        repair.liveRecords == unchanged.liveRecords;
    struct rusage usage {};
    getrusage(RUSAGE_SELF, &usage);
    std::cout << std::fixed << std::setprecision(3)
              << "label=" << label << '\n' << "files=" << files << '\n';
    printSample("repair_", repair);
    printSample("unchanged_", unchanged);
    std::cout << "snapshot_bytes=" << snapshotBefore.bytes << '\n'
              << "snapshot_unchanged=" << (snapshotBefore == snapshotAfter) << '\n'
              << "wal_bytes_before=" << walBefore.bytes << '\n'
              << "wal_bytes_after=" << walAfter.bytes << '\n'
              << "peak_process_memory_mib=" << usage.ru_maxrss / (1024.0 * 1024.0) << '\n'
              << "checks_passed=" << correct << '\n';
    require(correct, "Unchanged restart rewrote data or changed record counts");
}
#ifndef ME_COLLECTOR_DRIVER
int main(int argc, char** argv) {
    try {
        if (argc == 3 && std::string(argv[1]) == "prepare") prepare(std::stoul(argv[2]));
        else if (argc == 4 && std::string(argv[1]) == "run") run(argv[2], argv[3]);
        else if (argc == 3 && std::string(argv[1]) == "cleanup") {
            validateFixture(argv[2]);
            fs::remove_all(argv[2]);
        } else throw std::runtime_error("Usage: bench_local_startup prepare 20000 | run FIXTURE LABEL | cleanup FIXTURE");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
#endif
