// A bounded, standalone benchmark for durable per-volume startup/reconciliation.
// See benchmarks/bench_volume_startup.md for build/run instructions.
#include "VolumeIndexManager.h"
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <sys/resource.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

struct Artifact {
    uint64_t size = 0;
    int64_t seconds = 0;
    long nanoseconds = 0;
};
static Artifact inspect(const fs::path& path) {
    struct stat st {};
    if (stat(path.c_str(), &st) != 0) throw std::runtime_error("Missing benchmark artifact: " + path.string());
    return {static_cast<uint64_t>(st.st_size), st.st_mtimespec.tv_sec, st.st_mtimespec.tv_nsec};
}
static bool sameModification(const Artifact& a, const Artifact& b) {
    return a.seconds == b.seconds && a.nanoseconds == b.nanoseconds;
}
static double milliseconds(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}
static double startAndWait(VolumeIndexManager& manager) {
    const auto start = Clock::now();
    manager.start();
    manager.waitForIdle();
    return milliseconds(start);
}
static void finishReplay(VolumeIndexManager& manager) {
    const auto deadline = Clock::now() + std::chrono::seconds(20);
    for (;;) {
        manager.waitForIdle();
        bool syncing = false;
        for (const auto& database : manager.databases()) syncing |= database.syncing;
        if (!syncing) return;
        if (Clock::now() >= deadline) throw std::runtime_error("FSEvents replay did not finish within 20 seconds");
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
}

int main(int argc, char** argv) {
    try {
        const size_t files = argc > 1 ? std::stoul(argv[1]) : 20000;
        if (files < 1000 || files > 50000) throw std::runtime_error("File count must be between 1,000 and 50,000");
        char pattern[] = "/private/tmp/maceverything-volume-bench-XXXXXX";
        char* created = mkdtemp(pattern);
        if (!created) throw std::runtime_error("Unable to create benchmark directory");
        const fs::path base = created;
        struct Cleanup {
            fs::path path;
            ~Cleanup() { std::error_code error; fs::remove_all(path, error); }
        } cleanup {base};
        const auto volume = base / "BenchmarkVolume";
        const auto storage = base / "indexes";
        fs::create_directories(volume);
        const auto generationStart = Clock::now();
        constexpr size_t filesPerDirectory = 200;
        for (size_t i = 0; i < files; ++i) {
            const auto directory = volume / ("folder-" + std::to_string(i / filesPerDirectory));
            if (i % filesPerDirectory == 0) fs::create_directory(directory);
            std::ofstream file(directory / ("document-" + std::to_string(i) + ".txt"), std::ios::binary);
            if (!(file << "benchmark\n")) throw std::runtime_error("Unable to write benchmark fixture");
        }
        const double generationMs = milliseconds(generationStart);
        ServiceConfig config;
        config.scanRoots = {"/Users/example/Documents"}; // A mounted external volume remains eligible.
        config.realtimeMonitoring = false; // Startup replay still runs; idle background changes do not affect the samples.
        std::atomic<bool> online {true};
        auto provider = [&] {
            if (!online.load()) return std::vector<VolumeIndexInfo>{};
            return std::vector<VolumeIndexInfo>{{"benchmark-volume-uuid", "Benchmark", volume.string(), true}};
        };
        fs::path snapshotPath;
        fs::path walPath;
        uint32_t firstCount = 0;
        double initialMs = 0;
        Artifact initialSnapshot;
        {
            VolumeIndexManager manager(config, storage.string(), provider);
            initialMs = startAndWait(manager);
            finishReplay(manager);
            firstCount = manager.searchableEngines("benchmark-volume-uuid").at(0).second->liveRecordCount();
            manager.shutdown();
        }
        for (const auto& file : fs::recursive_directory_iterator(storage)) {
            if (file.path().filename() == "index.v6") snapshotPath = file.path();
            if (file.path().filename() == "index.wal") walPath = file.path();
        }
        initialSnapshot = inspect(snapshotPath);
        const auto initialWAL = inspect(walPath);

        // The saved mount path really disappears during the offline load.
        online = false;
        fs::rename(volume, base / "DisconnectedVolume");
        double offlineMs = 0;
        uint32_t offlineCount = 0;
        {
            VolumeIndexManager manager(config, storage.string(), provider);
            offlineMs = startAndWait(manager);
            const auto database = manager.searchableEngines("benchmark-volume-uuid").at(0);
            if (database.first.online) throw std::runtime_error("Expected an offline database");
            offlineCount = database.second->liveRecordCount();
            manager.shutdown();
        }
        const bool offlineSnapshotUnchanged = sameModification(initialSnapshot, inspect(snapshotPath));
        fs::rename(base / "DisconnectedVolume", volume);
        online = true;
        double reconnectMs = 0;
        double reconcileMs = 0;
        uint32_t recordsBefore = 0;
        uint32_t recordsAfter = 0;
        uint32_t liveBefore = 0;
        uint32_t liveAfter = 0;
        Artifact walBefore, walAfter, snapshotBefore, snapshotAfter;
        {
            VolumeIndexManager manager(config, storage.string(), provider);
            reconnectMs = startAndWait(manager);
            finishReplay(manager);
            const auto engine = manager.searchableEngines("benchmark-volume-uuid").at(0).second;
            recordsBefore = engine->recordCount();
            liveBefore = engine->liveRecordCount();
            walBefore = inspect(walPath);
            snapshotBefore = inspect(snapshotPath);
            const auto reconcileStart = Clock::now();
            manager.rebuildOnlineVolumes();
            manager.waitForIdle();
            reconcileMs = milliseconds(reconcileStart);
            finishReplay(manager);
            recordsAfter = engine->recordCount();
            liveAfter = engine->liveRecordCount();
            manager.shutdown();
            walAfter = inspect(walPath);
            snapshotAfter = inspect(snapshotPath);
        }
        const auto expectedRecords = files + (files + filesPerDirectory - 1) / filesPerDirectory;
        const bool correct = firstCount == expectedRecords && offlineCount == firstCount &&
            recordsBefore == recordsAfter && liveBefore == firstCount && liveAfter == firstCount && walBefore.size == walAfter.size &&
            sameModification(snapshotBefore, snapshotAfter) && offlineSnapshotUnchanged;
        struct rusage resources {};
        getrusage(RUSAGE_SELF, &resources);
        std::cout << std::fixed << std::setprecision(3)
            << "files=" << files << '\n'
            << "directories=" << (files + filesPerDirectory - 1) / filesPerDirectory << '\n'
            << "fixture_generation_ms=" << generationMs << '\n'
            << "initial_start_ms=" << initialMs << '\n'
            << "initial_records=" << firstCount << '\n'
            << "snapshot_bytes=" << initialSnapshot.size << '\n'
            << "initial_wal_bytes=" << initialWAL.size << '\n'
            << "offline_load_ms=" << offlineMs << '\n'
            << "offline_records=" << offlineCount << '\n'
            << "offline_snapshot_mtime_unchanged=" << offlineSnapshotUnchanged << '\n'
            << "reconnect_start_ms=" << reconnectMs << '\n'
            << "unchanged_reconcile_ms=" << reconcileMs << '\n'
            << "records_before=" << recordsBefore << '\n'
            << "records_after=" << recordsAfter << '\n'
            << "live_records_before=" << liveBefore << '\n'
            << "live_records_after=" << liveAfter << '\n'
            << "wal_bytes_before=" << walBefore.size << '\n'
            << "wal_bytes_after=" << walAfter.size << '\n'
            << "snapshot_mtime_before=" << snapshotBefore.seconds << '.' << std::setw(9) << std::setfill('0') << snapshotBefore.nanoseconds << '\n'
            << "snapshot_mtime_after=" << snapshotAfter.seconds << '.' << std::setw(9) << std::setfill('0') << snapshotAfter.nanoseconds << '\n'
            << std::setfill(' ') << "snapshot_mtime_unchanged=" << sameModification(snapshotBefore, snapshotAfter) << '\n'
            << "peak_process_memory_mib=" << resources.ru_maxrss / (1024.0 * 1024.0) << '\n'
            << "checks_passed=" << correct << '\n';
        return correct ? 0 : 1;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 2;
    }
}
