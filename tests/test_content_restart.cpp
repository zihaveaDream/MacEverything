// Standalone Core test. Compile with -fno-access-control, like test_event_reconciliation.cpp.
#include "../MacEverything/Core/ServiceEngine.h"
#include "../MacEverything/Core/ContentSearch.h"
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>

namespace fs = std::filesystem;

static void require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
    std::cout << "PASS " << message << '\n';
}

int main() {
    auto base = (fs::temp_directory_path() / "content-restart-XXXXXX").string();
    if (!mkdtemp(base.data())) throw std::runtime_error("Cannot create test fixture");
    const auto root = fs::path(base) / "data";
    fs::create_directory(root);
    ServiceConfig cfg;
    cfg.scanRoots = {root.string()};
    cfg.cachePath = base + "/cache";
    cfg.automaticMaintenanceEnabled = cfg.realtimeMonitoring = false;

    const auto timestamp = fs::file_time_type::clock::now();
    auto write = [&](const char* name, const char* token, size_t nul = 0) {
        std::string data(16384, 'x');
        data.replace(12000, std::strlen(token), token);
        if (nul) data[nul] = '\0';
        std::ofstream(root / name, std::ios::binary) << data;
        fs::last_write_time(root / name, timestamp);
    };
    auto record = [&](const char* name) {
        struct stat st{};
        if (stat((root / name).c_str(), &st)) throw std::runtime_error("Cannot stat fixture");
        // A device number from a previous mount is not a persistent identifier.
        return FileRecord{name, root.string(), 1, uint64_t(st.st_size), st.st_mtime, st.st_birthtime,
                          st.st_atime, st.st_ino, st.st_dev ^ 1};
    };
    auto restart = [&](std::vector<FileRecord> records, std::vector<std::string> extensions,
                       uint32_t count, auto verify) {
        ServiceEngine service(cfg);
        service.safeEngine()->loadRecords(std::move(records));
        auto index = service.safeContentIndex();
        index->setExtensions(extensions);
        std::promise<uint32_t> completion;
        auto done = completion.get_future();
        service.onContentIndexComplete = [&](uint32_t n) { completion.set_value(n); };
        service.setupContentPersistence();
        service.startContentIndexing();
        require(done.wait_for(std::chrono::seconds(10)) == std::future_status::ready &&
                done.get() == count, "completion reports expected indexed count");
        verify(*service.safeEngine(), *index);
        service.shutdown();
    };
    write("early.txt", "binarytoken", 8191);
    write("late.txt", "beyondtoken", 8192);
    write("story.txt", "firsttoken");
    write("cover.log", "covertoken");
    write("private.txt", "privatetoken");
    write("alias.txt", "aliastoken");
    auto alias = record("alias.txt");
    fs::remove(root / "alias.txt");
    fs::create_symlink(root / "story.txt", root / "alias.txt");
    require(!chmod((root / "private.txt").c_str(), 0) &&
            access((root / "private.txt").c_str(), R_OK) != 0, "fixture is unreadable");
    restart({record("early.txt"), record("late.txt"), record("story.txt"), record("cover.log"),
             record("private.txt"), alias}, {"TXT", "log"}, 3,
            [](auto& engine, auto& index) {
        require(index.queryCandidates("binarytoken").empty() &&
                index.queryCandidates("beyondtoken") == std::vector<uint32_t>{1},
                "NUL at byte 8191 excludes the file, byte 8192 stays searchable");
        require(index.queryCandidates("firsttoken") == std::vector<uint32_t>{2} &&
                index.queryCandidates("privatetoken").empty(), "no symlink or unreadable file indexed");
        const auto hits = searchFileContents(engine, index, "beyondtoken", 0);
        require(hits.size() == 1 && hits.front().matchOffset == 12000,
                "tail after the binary probe is searchable at the exact byte offset");
    });
    write("story.txt", "othertoken");
    write("late.txt", "nowbinary", 8191);
    write("early.txt", "nowplain");
    fs::remove(root / "cover.log");
    require(!chmod((root / "private.txt").c_str(), 0600), "permission restored");
    restart({record("early.txt"), record("late.txt"), record("story.txt"), record("private.txt")},
            {"txt", "log"}, 3, [](auto&, auto& index) {
        require(index.queryCandidates("firsttoken").empty() &&
                index.queryCandidates("othertoken") == std::vector<uint32_t>{2},
                "same-size same-mtime text overwrite changes the posting");
        require(index.queryCandidates("beyondtoken").empty() && !index.isFileIndexed(1) &&
                index.queryCandidates("nowplain") == std::vector<uint32_t>{0},
                "both binary to text and text to binary transitions are applied");
        require(index.queryCandidates("covertoken").empty() &&
                index.queryCandidates("privatetoken") == std::vector<uint32_t>{3},
                "deleted ID reused by a newly readable file");
    });
    require(!chmod((root / "private.txt").c_str(), 0), "revoke permission on indexed file");
    restart({record("early.txt"), record("late.txt"), record("story.txt"), record("private.txt")},
            {"txt", "log"}, 3, [](auto& engine, auto& index) {
        require(searchFileContents(engine, index, "privatetoken", 0).empty(),
                "cached candidates do not expose results after permission loss");
    });
    require(!chmod((root / "private.txt").c_str(), 0600), "restore indexed file permissions");
    write("swap.txt", "swaptoken");
    fs::rename(root / "swap.txt", root / "story.txt");
    cfg.contentExcludedPaths = {(root / "private.txt").string()};
    restart({record("story.txt"), record("early.txt"), record("private.txt")}, {"txt"}, 2,
            [](auto&, auto& index) {
        require(index.queryCandidates("swaptoken") == std::vector<uint32_t>{0} &&
                index.queryCandidates("nowplain") == std::vector<uint32_t>{1} &&
                index.queryCandidates("othertoken").empty() && index.queryCandidates("privatetoken").empty(),
                "atomic replacement and shifted IDs respect the new scope");
    });
    restart({record("story.txt"), record("early.txt")}, {}, 0, [](auto&, auto& index) {
        require(index.queryCandidates("swaptoken").empty(), "disabling extensions clears old postings");
    });
}
