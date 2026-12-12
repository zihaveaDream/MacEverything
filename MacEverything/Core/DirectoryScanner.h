#pragma once
#include "FileRecord.h"
#include <vector>
#include <queue>
#include <unordered_set>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <atomic>
#include <string>
#include <string_view>

struct ScanConfig {
    std::vector<std::string> excludedPaths;
    // Hard exclusions are never overridden by explicitly selected roots.
    std::vector<std::string> hardExcludedPaths;
    bool restrictToRootDevice = false;
    unsigned maxThreads = 0;
    const std::atomic<bool>* cancellationFlag = nullptr;
    std::vector<std::string> excludedPatterns;
    std::vector<std::string> systemAllowedPaths;
    bool includeHidden = false;
    bool includeSystem = false;
    bool includeAppBundleContents = false;
};

struct InodeKey {
    dev_t dev;
    uint64_t ino;
    bool operator==(const InodeKey& other) const {
        return dev == other.dev && ino == other.ino;
    }
};

struct InodeKeyHash {
    size_t operator()(const InodeKey& k) const {
        size_t h1 = std::hash<int32_t>{}(k.dev);
        size_t h2 = std::hash<uint64_t>{}(k.ino);
        return h1 ^ (h2 * 0x9e3779b97f4a7c15ULL + 0x9e3779b9 + (h1 << 6) + (h1 >> 2));
    }
};

class DirectoryScanner {
public:
    struct Stats {
        std::atomic<uint64_t> fileCount{0};
        std::atomic<uint64_t> dirCount{0};
        std::atomic<uint64_t> symlinkCount{0};
        std::atomic<uint64_t> otherCount{0};
        std::atomic<uint64_t> errorCount{0};
    };

    void scan(const std::string& rootPath);
    void scan(const std::vector<std::string>& rootPaths, const ScanConfig& config = {});
    void cancel() { cancelled_.store(true, std::memory_order_relaxed); queueCV_.notify_all(); }
    bool isCancelled() const { return cancelled_.load(std::memory_order_relaxed) ||
        (config_.cancellationFlag && config_.cancellationFlag->load(std::memory_order_relaxed)); }
    const Stats& getStats() const { return stats_; }

    // Move all per-thread results into a single flat vector. Call after scan completes.
    std::vector<FileRecord> takeResults();
    // Read after scan() finishes. Failed directory subtrees must retain cached records.
    const std::vector<std::string>& failedPaths() const { return failedPaths_; }
    bool wasPathScannedSuccessfully(const std::string& path) const;

private:
    std::queue<std::string> workQueue_;
    std::mutex queueMutex_;
    std::condition_variable queueCV_;
    // All scheduler state is guarded by queueMutex_. The caller is worker 0.
    std::vector<std::thread> workers_;
    size_t activeTasks_ = 0;
    size_t workerLimit_ = 1;
    bool stopping_ = false;
    std::atomic<bool> cancelled_{false};

    std::unordered_set<InodeKey, InodeKeyHash> visitedDirs_;
    std::mutex dedupMutex_;
    std::vector<std::pair<std::string, InodeKey>> rootIdentities_;
    std::vector<std::string> failedPaths_;
    std::mutex failureMutex_;
    ScanConfig config_;
    struct NamePattern {
        std::string text;
        bool suffix;
    };
    std::vector<NamePattern> asciiPatterns_;
    std::vector<std::string> remainingPatterns_;
    void preparePatterns();
    bool excludedName(std::string_view name, bool isDirectory) const;

    void dispatchAvailableLocked();

    std::vector<std::vector<FileRecord>> threadResults_;
    Stats stats_;

    void workerThread(int threadIndex);
    void scanDirectory(const std::string& dirPath, char* buffer, int threadIndex);
    void recordFailure(const std::string& path);
    bool isAllowedDevice(const std::string& path, dev_t device) const;
    bool tryVisitDirectory(dev_t dev, uint64_t ino);
    bool excludedPath(const std::string& fullPath, bool checkSystem) const;
};
