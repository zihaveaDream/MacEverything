// Standalone replay checks. Compile this driver with -fno-access-control
// against the same Core object files as test_all.
#include "../MacEverything/Core/ServiceEngine.h"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace fs = std::filesystem;

static void require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
    std::cout << "PASS " << message << '\n';
}

int main() {
    const auto base = fs::temp_directory_path() / ("event-replay-" + std::to_string(getpid()));
    if (!fs::create_directory(base)) throw std::runtime_error("fixture path already exists");
    const auto root = base / "data";
    const auto left = root / "a";
    const auto right = root / "a-";
    fs::create_directories(left / "b");
    fs::create_directories(right);
    std::ofstream(left / "b" / "one.txt") << "first";
    std::ofstream(right / "two.txt") << "second";
    ServiceConfig config;
    config.cachePath = (base / "cache").string();
    config.scanRoots = {root.string()};
    config.automaticMaintenanceEnabled = config.realtimeMonitoring = false;
    ServiceEngine service(config);
    auto engine = service.safeEngine();
    using Event = FileSystemWatcher::Event;
    constexpr auto renamed = kFSEventStreamEventFlagItemRenamed;
    constexpr auto directory = kFSEventStreamEventFlagItemIsDir;
    constexpr auto modified = kFSEventStreamEventFlagItemModified;
    constexpr auto removed = kFSEventStreamEventFlagItemRemoved;
    const std::vector<Event> burst{
        {left, directory | renamed, 1}, {left / "b", directory | renamed, 2},
        {right, directory | renamed, 3}, {left, directory | modified, 4}, {"", 0, 5}
    };
    std::vector<std::string> deferred;
    require(service.applyFSEvents(burst, engine, true, &deferred) &&
            deferred == std::vector<std::string>{left, right} && engine->recordCount() == 3,
            "replay coalesces roots and duplicate events without enumerating descendants");
    require(service.applyFSEvents(burst, engine) && engine->liveRecordCount() == 5 &&
            engine->recordCount() == 5, "live batch restores both subtrees without duplicate tombstones");
    const auto path = (left / "b" / "one.txt").string();
    const auto id = engine->indexForPath(path);
    require(id != UINT32_MAX && service.applyFSEvents(burst, engine) &&
            engine->indexForPath(path) == id && engine->recordCount() == 5,
            "duplicate live batches preserve unchanged IDs");
    const auto renamedFile = (left / "b" / "ONE.txt").string();
    fs::rename(path, renamedFile);
    require(service.applyFSEvents({{renamedFile, renamed, 6}, {path, renamed, 7}}, engine) &&
            engine->getRecord(engine->indexForPath(renamedFile)).name == "ONE.txt",
            "late old spelling does not overwrite case-only rename");
    std::ofstream(renamedFile) << "replacement";
    const auto count = engine->recordCount();
    require(service.applyFSEvents({{renamedFile, removed, 8}, {renamedFile, modified, 9}}, engine) &&
            engine->recordCount() == count + 1 && engine->getRecord(engine->indexForPath(renamedFile)).size == 11,
            "same-path replacement uses the final state once");
    const auto other = (right / "two.txt").string();
    fs::remove(other);
    fs::remove(renamedFile);
    require(service.applyFSEvents({{renamedFile, removed, 10}, {other, removed, 11},
                                   {left, kFSEventStreamEventFlagUnmount, 12}, {"", 0, 13}}, engine) &&
            engine->indexForPath(renamedFile) != UINT32_MAX && engine->indexForPath(other) == UINT32_MAX &&
            service.retryPaths() == std::vector<std::string>{left},
            "unmount blocks deletion only within the affected subtree");
    require(service.applyFSEvents({{"", kFSEventStreamEventFlagMustScanSubDirs, 14}}, engine) &&
            engine->indexForPath(renamedFile) == UINT32_MAX && service.retryPaths().empty(),
            "unknown event path repairs watched roots and resolves retry");
    fs::remove_all(left);
    require(service.applyFSEvents({{left, directory | removed, 15}}, engine) &&
            engine->liveRecordCount() == 1 && engine->indexForPath(right) != UINT32_MAX,
            "directory-only deletion preserves punctuation sibling");
    auto content = service.safeContentIndex();
    content->setExtensions({"txt"});
    service.setupContentPersistence();
    const auto text = right / "report.txt";
    auto visible = [&](const char* keyword, uint32_t target) {
        for (int i = 0; i < 400; ++i) {
            auto results = content->queryCandidates(keyword);
            if (results == std::vector<uint32_t>{target}) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return false;
    };
    std::ofstream(text) << "firsttoken";
    require(service.applyFSEvents({{right, directory | renamed, 16}}, engine) &&
            visible("firsttoken", engine->indexForPath(text)), "directory-only content addition");
    const auto oldID = engine->indexForPath(text);
    std::ofstream(text) << "replacementtoken";
    require(service.applyFSEvents({{right, directory | renamed, 17}}, engine) &&
            !content->isFileIndexed(oldID) && visible("replacementtoken", engine->indexForPath(text)),
            "directory-only replacement updates the content ID");
    fs::remove_all(right);
    require(service.applyFSEvents({{right, directory | removed, 18}}, engine) &&
            !content->indexedFileCount() && !engine->liveRecordCount(),
            "directory-only removal clears all content before losing the file IDs");
    config.excludedPatterns = {"node_modules", "*.temp"};
    service.updateConfig(config);
    for (const auto* name : {".private", "node_modules", "Build.temp", "Bundle.APP"}) {
        auto child = root / name / "child.txt";
        fs::create_directories(child.parent_path());
        std::ofstream(child) << "excluded";
        require(service.applyFSEvents({{child, modified, 19}}, engine) && !engine->liveRecordCount(),
                "a lone child event respects ancestor exclusions");
    }
    config.scanRoots.push_back((root / ".private").string());
    service.updateConfig(config);
    require(service.applyFSEvents({{root / ".private/child.txt", modified, 20}}, engine) &&
            engine->liveRecordCount() == 1, "explicit hidden root keeps its child");
    const auto bundle = root / "Bundle.APP";
    require(service.applyFSEvents({{bundle, directory | renamed, 21}}, engine) &&
            engine->getRecord(engine->indexForPath(bundle)).type == 5 &&
            engine->indexForPath(bundle / "child.txt") == UINT32_MAX,
            "uppercase app bundle uses the scanner type and preserves its boundary");
    require(service.applyFSEvents({{bundle, kFSEventStreamEventFlagMustScanSubDirs, 22}}, engine) &&
            engine->indexForPath(bundle / "child.txt") == UINT32_MAX &&
            engine->indexForPath(root / ".private/child.txt") != UINT32_MAX,
            "repair honors both the app boundary and an explicit hidden sibling root");
    service.shutdown();
}
