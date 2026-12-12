// Standalone Core benchmark. Build with -fno-access-control and the Core
// objects except ServiceEngine+Content.cpp.o (instrumented below). Run
// prepare DIR 4096 65536 25 once, then run DIR 4096 65536 25 per process.
// Time only the content phase, after the file records have been restored.
#include "ServiceEngine.h"
#include "SubtreeRecords.h"
#include "Logger.h"
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <libproc.h>
#include <stdexcept>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

// Count bytes returned to the production content reader, separately from
// the process-wide physical disk counter. Do not instrument any app builds.
static std::atomic<uint64_t> bytesRead{0}, readCalls{0};
static ssize_t countedRead(int fd, void* buffer, size_t size) {
    const ssize_t result = ::read(fd, buffer, size);
    readCalls.fetch_add(1, std::memory_order_relaxed);
    if (result > 0) bytesRead.fetch_add(result, std::memory_order_relaxed);
    return result;
}
#define read countedRead
#include "ServiceEngine+Content.cpp"
#undef read

static void require(bool value, const char* reason) {
    if (!value) throw std::runtime_error(reason);
}

struct Resources {
    rusage usage{};
    rusage_info_v4 info{};
    Resources() {
        require(getrusage(RUSAGE_SELF, &usage) == 0 &&
                proc_pid_rusage(getpid(), RUSAGE_INFO_V4, reinterpret_cast<rusage_info_t*>(&info)) == 0,
                "Cannot read process counters");
    }
    double cpuMs() const {
        return (usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) * 1000.0 +
               (usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1000.0;
    }
};

int main(int argc, char** argv) {
    const bool prepare = argc > 1 && std::string_view(argv[1]) == "prepare";
    require(argc == 6 && (prepare || std::string_view(argv[1]) == "run"),
            "Usage: prepare|run DIR FILE_COUNT FILE_BYTES BINARY_PERCENT");
    const auto base = fs::absolute(argv[2]);
    const auto root = base / "data";
    const auto count = std::stoul(argv[3]), size = std::stoul(argv[4]), percent = std::stoul(argv[5]);
    require(count > 0 && count < UINT32_MAX && size >= 8192 && size <= 1048576 && percent <= 100,
            "Bad fixture parameters");
    if (prepare) require(!fs::exists(base / "cache") && fs::create_directories(root),
                         "Fixture already exists");
    ServiceConfig cfg;
    cfg.scanRoots = {root.string()};
    const auto seed = base / "cache";
    cfg.cachePath = seed.string();
    if (!prepare) {
        cfg.cachePath = (base / "sample-XXXXXX").string();
        require(mkdtemp(cfg.cachePath.data()), "Cannot isolate sample cache");
        fs::copy_file(seed / "content_index.wal", fs::path(cfg.cachePath) / "content_index.wal");
        if (percent != 100)
            fs::copy_file(seed / "content_index.bin", fs::path(cfg.cachePath) / "content_index.bin");
    }
    cfg.automaticMaintenanceEnabled = cfg.realtimeMonitoring = false;
    ServiceEngine service(cfg);
    std::vector<std::string> extensions;
    for (int i = 0; i < 256; ++i) extensions.push_back("ext" + std::to_string(i));
    auto index = service.safeContentIndex();
    index->setExtensions(extensions);

    std::vector<FileRecord> records;
    std::vector<uint32_t> expected;
    for (uint32_t i = 0; i < count; ++i) {
        const auto name = "sample-" + std::to_string(i) + "." + extensions[i % extensions.size()];
        const auto path = root / name;
        const bool binary = (i + 1) * percent / 100 != i * percent / 100;
        if (!binary) expected.push_back(i);
        if (prepare) {
            std::string bytes(size, 'a');
            const auto suffix = "verifiedcontent" + std::to_string(i);
            bytes.replace(size - suffix.size(), suffix.size(), suffix);
            if (binary) bytes[8191] = 0;
            std::ofstream file(path, std::ios::binary);
            file.write(bytes.data(), size);
            file.close();
            require(file.good(), "Write failed");
        }
        struct stat st{};
        require(!lstat(path.c_str(), &st) && S_ISREG(st.st_mode) && uint64_t(st.st_size) == size,
                "Fixture file missing or invalid");
        records.push_back({name, root.string(), 1, size, st.st_mtime, st.st_birthtime,
                           st.st_atime, st.st_ino, st.st_dev});
    }
    service.safeEngine()->loadRecords(std::move(records));
    using Clock = std::chrono::steady_clock;
    std::promise<std::pair<uint32_t, Clock::time_point>> completed;
    auto future = completed.get_future();
    service.onContentIndexComplete = [&](uint32_t n) { completed.set_value({n, Clock::now()}); };
    const Resources before;
    const auto start = Clock::now();
    service.setupContentPersistence();
    const auto loaded = Clock::now();
    require(prepare || index->indexedFileCount() == expected.size(), "Content cache not restored");
    service.startContentIndexing();
    require(future.wait_for(std::chrono::minutes(3)) == std::future_status::ready,
            "Content verification timed out");
    const auto [indexed, done] = future.get();
    const Resources after;
    require(indexed == expected.size() && index->queryCandidates("verifiedcontent") == expected,
            "Incorrect IDs or completion count");
    const auto wal = fs::path(cfg.cachePath) / "content_index.wal";
    if (!prepare) require(fs::file_size(wal) == 8, "Unexpected content writes on restart");
    service.shutdown();
    require(fs::file_size(wal) == 8, "Unexpected WAL size");
    // Independently check each restored ID against its unique fixture suffix.
    uint64_t prefixHash = 14695981039346656037ULL;
    auto append = [](uint64_t hash, unsigned char c) { return (hash ^ c) * 1099511628211ULL; };
    for (size_t i = 0; i < size - 32; ++i) prefixHash = append(prefixHash, 'a');
    for (auto id : expected) {
        auto hash = prefixHash;
        const auto suffix = "verifiedcontent" + std::to_string(id);
        for (size_t i = suffix.size(); i < 32; ++i) hash = append(hash, 'a');
        for (auto c : suffix) hash = append(hash, c);
        ContentFileInfo info;
        require(index->getFileInfo(id, info) && info.contentHash == hash, "Content assigned to wrong ID");
    }
    const auto elapsed = [](auto duration) { return std::chrono::duration<double, std::milli>(duration).count(); };
    std::cout << "files=" << count << " indexed=" << expected.size() << " read_calls=" << readCalls
              << " logical_bytes=" << bytesRead
              << " disk_read_bytes=" << after.info.ri_diskio_bytesread - before.info.ri_diskio_bytesread
              << " load_ms=" << elapsed(loaded - start) << " verify_ms=" << elapsed(done - loaded)
              << " total_ms=" << elapsed(done - start) << " cpu_ms=" << after.cpuMs() - before.cpuMs()
              << " peak_mib=" << after.usage.ru_maxrss / 1048576.0 << " ids=pass\n";
}
