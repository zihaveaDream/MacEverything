#pragma once
#include "SubtreeRecords.h"

static void runSubtreeMappingTests() {
    for (const auto& options : {SearchEngineOptions{}, SearchEngineOptions::compressedMemoryMode(),
                                SearchEngineOptions{true, true, false}}) {
        SearchEngine engine(options);
        std::vector<FileRecord> records{
            {"Album", "/data", 2, 0, 9},
            {"direct.txt", "/data/Album", 1, 1, 10},
            {"keep.txt", "/data/Album-1", 1, 2, 11},
            {"nested.txt", "/data/Album/missing/child", 1, 3, 12},
            {"other.txt", "/data/album", 1, 4, 13},
            {"unchanged.txt", "/data/Album2", 1, 5, 14},
            {"accent.txt", "/data/é", 1, 6, 15},
            {"separate.txt", "/data/e\u0301", 1, 7, 16}
        };
        for (uint32_t i = 0; i < 48; ++i)
            records.push_back({"item" + std::to_string(i), "/outside", 1, i, 1});
        engine.loadRecords(std::move(records));
        auto collect = [&](const std::vector<std::string>& roots) {
            std::vector<uint32_t> result;
            check(SubtreeRecords::visit(engine, roots, [&](uint32_t id, const FileRecord& record) {
                result.push_back(id);
                return record.type != 0;
            }), "Subtree read completed without tombstones");
            return result;
        };
        check(collect({"/data/Album/", "/data/Album/missing", "/data/Album"}) ==
              std::vector<uint32_t>({1, 3}), "Overlapping roots visit exact descendants once in ID order");
        check(collect({"/data/é"}) == std::vector<uint32_t>({6}), "Unicode spelling is byte-exact");
        check(collect({"/"}).size() == 56, "Root reconciliation covers all live rows");
        check(!SubtreeRecords::visit(engine, {"/data/Album"}, [&](uint32_t, const FileRecord&) {
            engine.removeByPath("/data/Album/direct.txt");
            return true;
        }), "Concurrent mutation invalidates an unlocked comparison");
        engine.updateByPath("/data/Album/missing/child/nested.txt",
                            {"nested.txt", "/data/Album/new", 1, 99, 25});
        for (int i = 0; i < 33; ++i)
            engine.addRecord({"file", "/new/" + std::to_string(i), 1, 10, i});
        check(collect({"/data/Album"}).size() == 1 && collect({"/new"}).size() == 33,
              "Directory runs merge across additions and moved records");
        for (const char* unsafe : {"", "relative", "/", "///"})
            check(engine.removeByPathPrefix(unsafe) == 0, "Unsafe prefix cannot erase the database");
        check(SubtreeRecords::removeExact(engine, "/data/album/") == 1 &&
              engine.indexForPath("/data/Album") == 0, "Stale case-only delete preserves new spelling");
        const auto map = engine.compactRecords();
        check(!map.empty() && collect({"/data/Album"}) == std::vector<uint32_t>({map.at(56)}),
              "Compaction remaps children and drops stale IDs");
        check(engine.removeByPathPrefix("/DATA/album///") == 2 &&
              engine.indexForPath("/data/Album") == UINT32_MAX &&
              engine.indexForPath("/data/Album/new/nested.txt") == UINT32_MAX &&
              engine.indexForPath("/data/Album-1/keep.txt") != UINT32_MAX &&
              engine.indexForPath("/data/Album2/unchanged.txt") != UINT32_MAX,
              "Prefix deletion includes the root and keeps adjacent components");
        check(engine.removeByPathPrefix("/new/") == 33 && collect({"/new"}).empty(),
              "Dense prefix deletion leaves no stale children");
        check(engine.batchRescanPrefix("/data/Album2/", {{"replacement", "/data/Album2", 1, 1, 1}}) == 1 &&
              engine.indexForPath("/data/Album2/unchanged.txt") == UINT32_MAX &&
              collect({"/data/Album2"}).size() == 1,
              "Batch replacement normalizes the same path boundary and publishes new children");
    }
}

static void runStartupPathLookupTests() {
    std::cout << "\n═══ Startup path lookup regression ═══\n";
    runSubtreeMappingTests();
    const auto dir = fs::temp_directory_path() / ("me-startup-lookup-" + std::to_string(getpid()));
    fs::create_directories(dir);
    std::vector<FileRecord> records;
    constexpr uint32_t count = 100000;
    for (uint32_t i = 0; i < count; ++i) {
        FileRecord r;
        r.path = "/fixture/startup";
        r.name = "existing-" + std::to_string(i) + ".txt";
        r.type = 1;
        records.push_back(std::move(r));
    }
    SearchEngine source;
    source.loadRecords(std::move(records));
    FlatIndexWriter writer((dir / "index.v6").string());
    check(writer.fullRewrite(source, {}), "Startup fixture persisted");
    SearchEngine engine;
    check(writer.load(engine, nullptr), "Startup fixture loaded with deferred secondary indices");
    check(engine.isPhase2Pending(), "Startup lookup runs before Phase 2");
    const auto start = std::chrono::steady_clock::now();
    bool missing = true;
    for (int i = 0; i < 2000; ++i)
        missing &= engine.indexForPath("/fixture/startup/new-" + std::to_string(i)) == UINT32_MAX;
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    std::cout << "  100k records / 2000 absent lookups: " << ms << " ms\n";
    check(missing, "Absent paths remain absent");
    check(ms < 2000, "Absent indexed paths do not repeatedly scan the whole database");
    std::vector<WALEntry> entries;
    for (int i = 0; i < 1000; ++i) {
        WALEntry e;
        e.op = WALOp::Add;
        e.record.path = "/fixture/new-directory";
        e.record.name = "项目-" + std::to_string(i) + ".txt";
        e.record.type = 1;
        e.fullPath = e.record.path + "/" + e.record.name;
        entries.push_back(std::move(e));
    }
    WALEntry removed;
    removed.op = WALOp::Remove;
    removed.fullPath = "/fixture/startup/existing-0.txt";
    entries.push_back(std::move(removed));
    const auto replayStart = std::chrono::steady_clock::now();
    engine.replayWALEntries(std::move(entries));
    const double replayMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - replayStart).count();
    std::cout << "  1001 WAL operations: " << replayMs << " ms\n";
    check(replayMs < 2000, "Startup WAL replay remains bounded");
    check(engine.liveRecordCount() == count + 999, "WAL additions and deletion survive recovery");
    check(engine.indexForPath("/FIXTURE/NEW-DIRECTORY/项目-0.TXT") != UINT32_MAX,
          "Recovered paths support case-insensitive lookup");
    check(engine.indexForPath("/fixture/startup/existing-0.txt") == UINT32_MAX,
          "Deleted path does not reappear through fallback");
    const auto recoveredChildren = [&] {
        std::vector<uint32_t> ids;
        const bool complete = SubtreeRecords::visit(engine, {"/fixture/new-directory"},
            [&](uint32_t id, const FileRecord&) { ids.push_back(id); return true; });
        return complete && ids.size() == 1000 && ids.front() == count && ids.back() == count + 999;
    };
    check(recoveredChildren(), "WAL children indexed before Phase 2");
    const auto early = engine.query("xm", 0);
    check(early.size() == 1000, "Initials match every WAL addition while Phase 2 is pending");
    check(engine.query("xm ext:txt", 0) == early, "Initials work in compound queries during recovery");
    check(engine.query("ext:txt", 0).size() == count + 999,
          "Incomplete extension postings do not exclude live records");
    check(engine.query("case:xm", 0).empty(), "Pending fallback preserves case-sensitive semantics");
    engine.completePhase2();
    check(engine.query("xm", 0) == early, "Initials retain result identity and ordering through publication");
    check(recoveredChildren(), "Phase 2 retains the existing WAL child lists");
    check(engine.query("new-directory", 0).size() == 1000, "Phase 2 includes recovered directory paths");
    check(engine.query("xm", 0).size() == 1000, "Phase 2 includes recovered pinyin names");
    SearchEngineOptions options;
    options.enablePathIndex = false;
    SearchEngine unindexed(options);
    FileRecord record;
    record.name = "fallback.txt"; record.path = "/fixture"; record.type = 1;
    unindexed.loadRecords({record});
    check(unindexed.indexForPath("/fixture/fallback.txt") != UINT32_MAX &&
          unindexed.indexForPath("/fixture/missing.txt") == UINT32_MAX,
          "Explicitly disabled path index retains linear lookup");
    // Reuse an engine to ensure cached accelerators cannot filter the new snapshot.
    SearchEngine replacement;
    std::vector<FileRecord> chinese;
    chinese.reserve(20000);
    for (uint32_t i = 0; i < 20000; ++i) {
        const char* prefix = i % 3 == 0 ? "会议纪要" : "项目报告";
        chinese.push_back({prefix + std::to_string(i) + ".txt", "/fixture/repeated", 1});
    }
    replacement.loadRecords(std::move(chinese));
    check(writer.fullRewrite(replacement, {}), "Initials reload fixture persisted");
    check(writer.load(engine, nullptr), "Reload v6 over built secondary indices");
    const auto pending = engine.query("hyjy", 0);
    check(engine.isPhase2Pending() && pending.size() == 6667, "Pending initials return 6667 of 20000");
    check(engine.query("hyjy | no-other-term", 0).size() == 6667, "Pending initials in disjunction");
    check(engine.query("!hyjy ext:txt", 0).size() == 13333, "Pending initials in negation");
    std::thread build([&] { engine.completePhase2(); });
    std::thread concurrentBuild([&] { engine.completePhase2(); });
    engine.removeByPath("/fixture/repeated/会议纪要0.txt");
    engine.addRecord({"会议纪要附录.txt", "/fixture/new-parent", 1});
    build.join();
    concurrentBuild.join();
    check(!engine.isPhase2Pending() && engine.query("hyjy", 0).size() == 6667,
          "Concurrent publication retains additions and removals");
    check(engine.query("hyjyfl", 0).size() == 1 && engine.query("new-parent", 0).size() == 1,
          "Publication includes new pinyin and path terms");
    // An old background build must not publish over a freshly loaded v6
    // database, even when the two snapshots have the same record count.
    auto older = replacement.snapshotForV6();
    older.origNamePool.clear();
    older.namePool.clear();
    for (uint32_t i = 0; i < 20000; ++i) {
        const auto name = "stale_" + std::to_string(i) + ".txt";
        older.origNamePool.append(name);
        older.namePool.append(name);
    }
    engine.loadRecordsV6(std::move(older.origNamePool), std::move(older.namePool),
                         std::move(older.pathIndices), std::move(older.pathPool),
                         std::move(older.types), std::move(older.sizes), std::move(older.modTimes),
                         std::move(older.inodes), std::move(older.devIds));
    std::thread previousBuild([&] { engine.completePhase2(); });
    check(writer.load(engine, nullptr), "Reload during secondary build");
    previousBuild.join();
    engine.completePhase2();
    check(engine.query("hyjy", 0) == pending && engine.query("stale_", 0).empty(),
          "Only matching v6 generation may publish secondary indices");

    // Compaction can renumber every record while the background worker is
    // indexing the old snapshot. Check both identities and the complete list.
    check(writer.load(engine, nullptr), "Reload for concurrent compaction");
    engine.removeByPath("/fixture/repeated/会议纪要0.txt");
    std::thread beforeCompact([&] { engine.completePhase2(); });
    engine.compactRecords();
    beforeCompact.join();
    const auto compacted = engine.query("hyjy", 0);
    check(!engine.isPhase2Pending() && compacted.size() == 6666 &&
          std::all_of(compacted.begin(), compacted.end(), [&](uint32_t id) {
              return engine.getRecord(id).name.starts_with("会议纪要");
          }), "Compaction invalidates stale secondary publication");
    SearchEngineOptions noPinyin;
    noPinyin.enablePinyinInitials = false;
    SearchEngine disabled(noPinyin);
    check(writer.load(disabled, nullptr) && disabled.query("hyjy", 0).empty(),
          "Pinyin remains disabled while secondary indices are pending");
    disabled.completePhase2();
    check(disabled.query("hyjy", 0).empty(), "Pinyin remains disabled after publication");
    fs::remove_all(dir);
}
