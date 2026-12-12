// See scripts/run-index-regression.sh. The test driver alone is compiled with
// -fno-access-control so it can inject deterministic event batches.
#include "DatabaseQuery.h"
#include "ServiceEngine.h"
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <libproc.h>
#include <mach/mach.h>
#include <set>
#include <sys/stat.h>
#include <thread>

namespace fs = std::filesystem;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace {
void require(bool condition, const std::string& what) {
    if (!condition) throw std::runtime_error(what);
}

std::string key(const FileRecord& r) { return r.path + "/" + r.name; }

void writeFile(const fs::path& file, const std::string& content) {
    std::ofstream stream(file, std::ios::binary);
    stream << content;
    stream.close();
    require(stream.good(), "write " + file.string());
}

// Run only with the writer quiescent. A live ID must appear exactly once
// in the list belonging to its own parent, including after a remap.
void checkDirectoryMap(const SearchEngine& engine) {
    std::shared_lock lock(engine.mutex_);
    if (!engine.options().enablePathTrigramIndex && engine.pathIdxToRecords_.empty()) return;
    std::vector<bool> seen(engine.types_.size());
    uint32_t total = 0;
    for (size_t parent = 0; parent < engine.pathIdxToRecords_.size(); ++parent) {
        const auto& list = engine.pathIdxToRecords_[parent];
        require(std::is_sorted(list.begin(), list.end()), "directory posting order");
        for (auto id : list) {
            require(id < seen.size() && !seen[id] && engine.types_[id] &&
                    engine.pathIndices_[id] == parent, "invalid directory membership");
            seen[id] = true;
            ++total;
        }
    }
    require(total == engine.liveRecordCount(), "directory membership count");
    for (size_t id = 0; id < seen.size(); ++id)
        require(seen[id] == bool(engine.types_[id]), "missing live ID or indexed tombstone");
}

// Deliberately independent of DirectoryScanner and SearchEngine's filtering,
// identity and traversal. Names here describe the generated fixture only.
void checkTree(const fs::path& root, SearchEngine& engine, bool includeBundle = false) {
    checkDirectoryMap(engine);
    std::set<std::string> expected;
    for (fs::recursive_directory_iterator it(root), end; it != end; ++it) {
        const auto path = it->path();
        const auto name = path.filename().string();
        if (name == "skip" || name == ".hidden" || name == "cache9.TMP" || name == "one.LOG") {
            it.disable_recursion_pending();
            continue;
        }
        struct stat st {};
        require(lstat(path.c_str(), &st) == 0, "lstat " + path.string());
        const bool bundle = S_ISDIR(st.st_mode) && path.extension() == ".app";
        if (bundle && !includeBundle) it.disable_recursion_pending();
        const int type = bundle ? 5 : S_ISDIR(st.st_mode) ? 2 : S_ISLNK(st.st_mode) ? 3 : 1;
        expected.insert(path.string());
        const auto id = engine.indexForPath(path.string());
        require(id != UINT32_MAX, "missing " + path.string());
        const auto r = engine.getRecord(id);
        require(key(r) == path && r.type == type && r.inode == st.st_ino &&
                r.devId == st.st_dev && r.birthTime == st.st_birthtime &&
                r.modTime == st.st_mtime && r.size == (type == 1 ? uint64_t(st.st_size) : 0),
                "metadata mismatch " + path.string());
        // Enumerating directories can itself advance their access time.
        if (type == 1) require(r.accessTime == st.st_atime, "atime " + path.string());
    }
    require(engine.liveRecordCount() == expected.size(), "live count mismatch");
    for (const auto& r : engine.exportRecords())
        require(expected.erase(key(r)) == 1, "unexpected or duplicate " + key(r));
    require(expected.empty(), "record not exported");
}

void checkEvents(const fs::path& dir, bool accelerated) {
    const fs::path tree = dir / (accelerated ? "tree" : "fallback");
    for (const auto sub : {"ab/deep", "ab2", "ab-other", "empty", "skip", "Test.app/Contents"})
        fs::create_directories(tree / sub);
    for (const auto name : {"ab/deep/会议纪要.txt", "ab/café", "ab2/cafe\u0301", "ab-other/other",
                            ".hidden", "one.LOG", "cache9.TMP", "skip/item", "Test.app/Contents/test"})
        writeFile(tree / name, "fixture");
    fs::create_hard_link(tree / "ab/café", tree / "hard");
    fs::create_directory_symlink("ab", tree / "alias");
    ServiceConfig cfg;
    cfg.scanRoots = {tree.string()};
    cfg.cachePath = (dir / "cache").string();
    cfg.realtimeMonitoring = cfg.contentIndexingEnabled = cfg.automaticMaintenanceEnabled = false;
    cfg.hardExcludedPaths = {(tree / "skip").string()};
    cfg.excludedPatterns = {"*.log", "cache[0-9].tmp"};
    cfg.enablePathTrigramIndex = accelerated;
    cfg.includeAppBundleContents = !accelerated;
    ServiceEngine service(cfg);
    const auto engine = service.safeEngine();
    require(service.reconcileRoots(cfg.scanRoots, engine), "initial scan");
    checkTree(tree, *engine, !accelerated);
    const auto physical = engine->recordCount();
    const auto stable = engine->indexForPath((tree / "ab2/cafe\u0301").string());
    uint64_t eventID = 0;
    auto apply = [&](std::initializer_list<std::string> paths) {
        std::vector<FileSystemWatcher::Event> events;
        for (const auto& path : paths)
            events.push_back({(tree / path).string(),
                kFSEventStreamEventFlagItemIsDir | kFSEventStreamEventFlagItemRenamed, ++eventID});
        require(service.applyFSEvents(events, engine), "directory events");
        require(service.retryPaths().empty(), "unexpected retries");
        checkTree(tree, *engine, !accelerated);
        require(engine->indexForPath((tree / "ab2/cafe\u0301").string()) == stable, "stable ID changed");
    };
    apply({"ab", "ab/deep", "ab-other", "ab", "ab2"});
    require(engine->recordCount() == physical, "no-op scan appended records");
    writeFile(tree / "ab/deep/会议纪要.txt", "replacement");
    writeFile(tree / "ab-other/fresh", "sibling");
    apply({"ab", "ab-other"});
    // A failed scan root cannot authorize deletion. A readable sibling can
    // still introduce an item in the same scan. Retry after restoring the root.
    const auto oldID = engine->indexForPath((tree / "ab/deep/会议纪要.txt").string());
    const auto hidden = dir / "unmounted";
    fs::rename(tree / "ab", hidden);
    writeFile(tree / "ab-other/next", "sibling");
    require(!service.reconcileRoots({(tree / "ab").string(), (tree / "ab-other").string()}, engine),
            "unavailable root reported as scanned");
    require(!service.retryPaths().empty() && oldID != UINT32_MAX &&
            engine->indexForPath((tree / "ab/deep/会议纪要.txt").string()) == oldID &&
            engine->indexForPath((tree / "ab-other/next").string()) != UINT32_MAX, "partial retry");
    fs::rename(hidden, tree / "ab");
    apply({"ab", "ab-other"});
    fs::rename(tree / "ab", tree / "moved");
    apply({"ab", "moved", "ab", "moved"});
    fs::rename(tree / "moved", dir / (accelerated ? "outside" : "outside-fallback"));
    apply({"moved"});
    engine->compactRecords();
    checkTree(tree, *engine, !accelerated);
    service.shutdown();
    std::cout << "lstat and directory events pathTrigram=" << accelerated << " passed\n";
}

std::vector<FileRecord> corpus(size_t count) {
    std::vector<FileRecord> rows;
    const std::string names[] = {"binary", "binary", "binary", "会议纪要", "test_main", "config",
                                 "README", "文档", "项目", "binary", "binary", "binary"};
    for (size_t i = 0; i < count; ++i) {
        const auto name = names[i % std::size(names)] + "-" + std::to_string(i) +
                          (i % 7 == 0 ? ".swift" : ".cpp");
        rows.push_back({name, "/fixture/src/" + std::to_string(i / 50), 1, i + 10,
                        1700000000 + long(i % 53), 1650000000, 1710000000, i + 1, 43});
    }
    return rows;
}

void compareQueries(const fs::path& dir) {
    std::ifstream queries(dir.parent_path() / "queries.tsv");
    std::vector<std::pair<bool, std::string>> cases;
    std::string line;
    while (std::getline(queries, line)) cases.emplace_back(line[0] == '1', line.substr(2));
    require(cases.size() > 30, "query fixture");
    for (const auto q : {"bi", "binary", "hyjy", "case:README", "regex:binary-[12]", "size:>4kb",
                         "dm:2023", "<binary | 会议纪要> ext:cpp", "path:src", "会议纪要"})
        cases.emplace_back(true, q);

    auto first = std::make_shared<SearchEngine>();
    auto second = std::make_shared<SearchEngine>();
    auto rows = corpus(24000);
    first->loadRecords(std::vector<FileRecord>(rows));
    second->loadRecords(corpus(333));
    const std::vector<IndexDatabaseSource> sources = {
        {"internal", "local", "/", true, false, first},
        {"external", "offline", "/fixture", false, false, second}
    };
    std::ofstream out(dir / "results.tsv");
    for (int phase = 0; phase < 2; ++phase) {
        if (phase) {
            for (size_t i = 0; i < rows.size(); i += 11)
                require(first->removeByPath(key(rows[i])), "delete before compaction");
            first->compactRecords();
        }
        checkDirectoryMap(*first);
        for (const auto& [trigram, q] : cases) {
            for (const uint32_t limit : {1u, 100u, 10000u, 0u}) {
                QueryTimingInfo t;
                const auto ids = first->query(q, limit, trigram, t);
                require(!limit || ids.size() <= limit, "limit " + q);
                if (q == "binary" && !phase)
                    require(ids.size() == (limit ? limit : 12000), "broad count");
                out << phase << '\t' << q << '\t' << limit << '\t' << ids.size();
                std::set<uint32_t> seen;
                for (const auto id : ids) {
                    const auto rec = first->getRecord(id);
                    require(rec.type && seen.insert(id).second, "duplicate or tombstone " + q);
                    out << '\t' << key(rec);
                }
                out << '\n';
            }
            for (const bool recent : {false, true}) {
                const auto results = queryIndexDatabases(sources, q, 101, 0, recent, trigram);
                require(results.size() <= 101, "cross-database limit");
                out << q << '\t' << recent;
                for (const auto& result : results)
                    out << '\t' << result.databaseID << '/' << result.databaseName << '/'
                        << result.online << '/' << key(result.record);
                out << '\n';
            }
        }
    }
    out.close();
    require(out.good(), "write results");
    std::cout << "queries=" << cases.size() << " phases=2 limits=4 sources=2\n";
}

IndexPersistence storage(const fs::path& dir, std::shared_ptr<SearchEngine> engine) {
    return IndexPersistence(engine, (dir / "index.bin").string(), (dir / "index.wal").string(),
        (dir / "index.pages").string(), (dir / "index.ptable").string(), (dir / "index.v6").string());
}

void prepare(const fs::path& dir) {
    auto engine = std::make_shared<SearchEngine>();
    auto records = corpus(200);
    engine->loadRecords(std::vector<FileRecord>(records));
    auto persistence = storage(dir, engine);
    persistence.attachWAL();
    IndexMetadata metadata;
    metadata.extra["config_signature"] = "isolated-fixture";
    metadata.extra["pending"] = "/fixture/unreadable";
    metadata.lastEventId = 701;
    persistence.flush(metadata, true);
    metadata.lastEventId = 702;
    persistence.flush(metadata, true);
    require(persistence.loadedMetadata().lastEventId == 702, "checkpoint");
    records[0].size = 99;
    engine->updateByPath(key(records[0]), FileRecord(records[0]));
    require(engine->removeByPath(key(records[1])), "remove");
    // Simulate interruption between the switch to the second segment and
    // snapshot promotion. Last writer must win even for a repeated path.
    IndexWAL segment;
    require(segment.open((dir / "index.wal.new").string()), "open second segment");
    records[0].size = 101;
    require(segment.append(WALOp::Update, key(records[0]), records[0]), "update in second segment");
    require(segment.append(WALOp::Remove, key(records[2])), "remove in second segment");
    segment.close();
}

// A narrowed scope and a damaged recovery segment can arrive on the same
// launch. Verify initial publication, new content IDs and subsequent writes.
void scopeRecovery(const fs::path& root) {
    const auto fixture = root / "scope-recovery";
    const auto keep = fixture / "docs";
    const auto drop = fixture / "docs-archive";
    const auto cache = fixture / "cache";
    for (const auto& dir : {keep, drop, cache}) fs::create_directories(dir);
    const auto visible = keep / "visible.txt";
    const auto archived = drop / "archived.txt";
    writeFile(visible, "currentword");
    writeFile(archived, "formerword");
    ServiceConfig cfg;
    cfg.cachePath = cache.string();
    cfg.scanRoots = {keep.string(), drop.string()};
    cfg.realtimeMonitoring = cfg.automaticMaintenanceEnabled = false;

    auto launch = [&](size_t count, bool checkInitial) {
        std::promise<bool> published;
        std::promise<uint32_t> indexed;
        auto ready = published.get_future();
        auto done = indexed.get_future();
        ServiceEngine service(cfg);
        service.safeContentIndex()->setExtensions({"txt"});
        service.onContentIndexComplete = [&](uint32_t n) { indexed.set_value(n); };
        service.startIncremental([&](uint32_t, bool) {
            published.set_value(service.safeEngine()->indexForPath(archived) == UINT32_MAX);
        });
        const bool started = ready.wait_for(15s) == std::future_status::ready;
        const bool completed = started && done.wait_for(15s) == std::future_status::ready;
        auto engine = service.safeEngine();
        auto content = service.safeContentIndex();
        service.shutdown();
        require(completed && done.get() == count, "scope recovery content completion");
        require(!checkInitial || ready.get(), "archived path visible in initial cache");
        require(engine->liveRecordCount() == count && engine->indexForPath(visible) != UINT32_MAX,
                "scope recovery file set");
        require(content->queryCandidates("currentword") ==
                std::vector<uint32_t>{engine->indexForPath(visible)}, "content points to wrong file");
        if (checkInitial) {
            require(engine->indexForPath(archived) == UINT32_MAX &&
                    content->queryCandidates("formerword").empty(), "removed scope still searchable");
        }
    };
    launch(2, false);
    const auto newer = (cache / "index.wal.new").string();
    {
        IndexWAL wal;
        require(wal.open(newer) && wal.append(WALOp::Remove, visible.string()), "write recovery prefix");
        wal.close();
        std::ofstream(newer, std::ios::app | std::ios::binary).put(1);
    }
    cfg.scanRoots = {keep.string()};
    launch(1, true);
    require(fs::exists(archived), "scope change modified the original file");
    require(!fs::exists(newer), "failed to retire corrupt recovery segment");
    {
        auto engine = std::make_shared<SearchEngine>();
        auto store = storage(cache, engine);
        store.load();
        require(!store.needsReconciliation() && engine->liveRecordCount() == 1 &&
                engine->indexForPath(visible) != UINT32_MAX, "recovered snapshot did not reopen");
        store.attachWAL();
        engine->addRecord({"additional.txt", keep.string(), 1, 12, 1});
    }
    auto engine = std::make_shared<SearchEngine>();
    auto store = storage(cache, engine);
    store.load();
    require(engine->indexForPath(keep / "additional.txt") != UINT32_MAX &&
            engine->indexForPath(archived) == UINT32_MAX, "post-recovery WAL did not replay");
    std::cout << "narrow scope, damaged .new, content IDs and follow-up WAL passed\n";
}

void interruptedSnapshot(const fs::path& root) {
    const auto dir = root / "interrupted";
    require(fs::create_directory(dir), "fresh interruption fixture");
    auto records = corpus(12);
    {
        auto engine = std::make_shared<SearchEngine>();
        engine->loadRecords(std::vector<FileRecord>(records));
        auto persistence = storage(dir, engine);
        persistence.attachWAL();
        persistence.flush(500, true);
        require(fs::is_regular_file(dir / "index.v6"), "snapshot before interruption");
        // Force creation of the temporary snapshot to fail, without touching
        // permissions, storage quotas or existing files outside this fixture.
        require(fs::create_directory(dir / "index.v6.tmp"), "snapshot failure fixture");
        require(engine->removeByPath(key(records[4])), "remove before failed snapshot");
        persistence.flush(501, true);
        require(persistence.loadedMetadata().lastEventId == 500, "cursor advanced on failure");
        require(engine->removeByPath(key(records[8])), "remove after failed snapshot");
    }
    auto restored = std::make_shared<SearchEngine>();
    auto persistence = storage(dir, restored);
    require(persistence.load() == 500 && restored->liveRecordCount() == 10 &&
            restored->indexForPath(key(records[4])) == UINT32_MAX &&
            restored->indexForPath(key(records[8])) == UINT32_MAX, "snapshot failure recovery");
    const auto damaged = (dir / "damaged.wal").string();
    IndexWAL wal;
    require(wal.open(damaged), "fault WAL");
    for (size_t i = 0; i < 3; ++i)
        require(wal.append(WALOp::Add, key(records[i]), records[i]), "fault append");
    wal.close();
    std::ifstream input(damaged, std::ios::binary);
    std::string bytes((std::istreambuf_iterator<char>(input)), {});
    require(bytes.size() > 8 && IndexWAL::readAll(damaged).size() == 3, "intact WAL");
    bytes.back() ^= 1;
    writeFile(damaged + ".crc", bytes);
    writeFile(damaged + ".short", bytes.substr(0, bytes.size() - 7));
    for (auto suffix : {".crc", ".short"}) {
        auto valid = IndexWAL::readAll(damaged + suffix);
        require(valid.size() == 2 && valid[0].fullPath == key(records[0]) &&
                valid[1].fullPath == key(records[1]), "WAL did not stop at last intact record");
    }
    std::cout << "failed snapshot, cursor, bad CRC and short WAL recovery passed\n";
}

void reopen(const fs::path& dir) {
    auto engine = std::make_shared<SearchEngine>();
    auto persistence = storage(dir, engine);
    require(persistence.load("isolated-fixture") == 702, "reopened cursor");
    require(persistence.loadedMetadata().extra.at("pending") == "/fixture/unreadable", "metadata");
    engine->completePhase2();
    auto records = corpus(200);
    records[0].size = 101;
    checkDirectoryMap(*engine);
    require(engine->liveRecordCount() == 198, "recovered count");
    for (size_t i = 0; i < records.size(); ++i) {
        const auto& r = records[i];
        auto idx = engine->indexForPath(key(r));
        if (i == 1 || i == 2) {
            require(idx == UINT32_MAX, "deleted entry reappeared");
            continue;
        }
        const auto got = engine->getRecord(idx);
        require(key(got) == key(r) && got.size == r.size && got.type == r.type &&
                got.inode == r.inode && got.devId == r.devId && got.modTime == r.modTime &&
                got.birthTime == r.birthTime && got.accessTime == r.accessTime,
                "recovery mismatch " + key(r));
    }
    std::cout << "reopened " << dir.filename() << " cursor=702 live=198 segments=2 passed\n";
}

// Parents are stored in a separate pool. Hash construction, membership
// checks and prefix searches must agree for cased non-ASCII directories.
void unicodeDirectory(const fs::path& dir) {
    for (bool acceleration : {true, false}) {
        SearchEngineOptions options;
        options.enablePathTrigramIndex = acceleration;
        const std::string exact = "/fixture/Ä/X.txt";
        const std::string folded = "/fixture/ä/x.txt";
        SearchEngine engine(options);
        engine.loadRecords({{"X.txt", "/fixture/Ä", 1, 4, 1},
                            {"nested.txt", "/fixture/Ä/Child", 1, 2, 1},
                            {"other.txt", "/fixture/Ä2", 1, 8, 1}});
        auto verify = [&](const SearchEngine& db, uint64_t size, const std::string& phase) {
            const auto id = db.indexForPath(exact);
            require(id != UINT32_MAX && db.indexForPath(folded) == id, phase + " lookup " + exact);
            const auto record = db.getRecord(id);
            require(key(record) == exact && record.size == size && db.liveRecordCount() == 3,
                    phase + " replacement identity");
            require(db.indexForPath("/fixture/ä/child/nested.txt") != UINT32_MAX,
                    phase + " descendant");
        };
        verify(engine, 4, "initial");
        engine.updateByPath(exact, {"X.txt", "/fixture/Ä", 1, 12, 2});
        verify(engine, 12, "updated");
        require(!engine.compactRecords().empty(), "no compaction of replaced ID");
        verify(engine, 12, "compacted");
        checkDirectoryMap(engine);
        FlatIndexWriter writer((dir / (acceleration ? "unicode.v6" : "unicode-linear.v6")).string());
        require(writer.fullRewrite(engine, {}), "save Unicode fixture");
        SearchEngine restored(options);
        require(writer.load(restored, nullptr), "reload Unicode fixture");
        verify(restored, 12, "v6 pending");
        restored.completePhase2();
        verify(restored, 12, "v6 ready");
        checkDirectoryMap(restored);
        require(restored.removeByPathPrefix("/fixture/ä/") == 2 &&
                restored.indexForPath(exact) == UINT32_MAX &&
                restored.indexForPath("/fixture/Ä/Child/nested.txt") == UINT32_MAX &&
                restored.liveRecordCount() == 1 &&
                restored.indexForPath("/fixture/Ä2/other.txt") != UINT32_MAX,
                "Unicode directory prefix removal");
        checkDirectoryMap(restored);
        std::cout << "Unicode parent pathTrigram=" << acceleration << " passed\n";
    }
}

// Record known discrepancies in the baseline, require exact answers from B.
void boundaries(const fs::path& dir, bool strict) {
    std::vector<FileRecord> rows;
    for (int i = 0; i < 6667; ++i)
        rows.push_back({"会议纪要-" + std::to_string(i), "/fixture/docs", 1, 1, 1});
    SearchEngine source;
    source.loadRecords(std::move(rows));
    FlatIndexWriter writer((dir / "boundary.v6").string());
    require(writer.fullRewrite(source, {}), "save boundary");
    SearchEngine restored;
    require(writer.load(restored, nullptr), "load boundary");
    const auto before = restored.query("hyjy", 0);
    restored.completePhase2();
    const auto after = restored.query("hyjy", 0);
    require(after.size() == 6667 && std::set<uint32_t>(after.begin(), after.end()).size() == 6667,
            "ready pinyin");
    bool ok = before == after;
    std::cout << "pinyin pending=" << before.size() << " ready=" << after.size() << '\n';
    for (bool enabled : {true, false}) {
        SearchEngineOptions opts;
        opts.enablePathTrigramIndex = enabled;
        SearchEngine engine(opts);
        engine.loadRecords({{"root", "/fixture", 2, 0, 1}, {"first", "/fixture/root", 1, 1, 1},
                            {"second", "/fixture/root/no-directory-record/deep", 1, 1, 1},
                            {"neighbor", "/fixture/root2", 1, 1, 1}});
        auto removed = engine.removeByPathPrefix("/fixture/root/");
        std::cout << "trailing slash pathTrigram=" << enabled << " removed=" << removed << '\n';
        ok &= removed == 3 && engine.liveRecordCount() == 1 &&
              engine.indexForPath("/fixture/root2/neighbor") != UINT32_MAX;
        auto unsafe = engine.removeByPathPrefix("");
        std::cout << "empty prefix removed=" << unsafe << '\n';
        ok &= unsafe == 0;
    }
    if (strict) require(ok, "boundary assertions");
}

void reportResources(int64_t seconds, uint64_t writes, uint64_t queries, SearchEngine& engine) {
    mach_task_basic_info_data_t info{};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    require(task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&info, &count) == KERN_SUCCESS,
            "resident memory");
    std::vector<proc_fdinfo> fds(1024);
    const int bytes = proc_pidinfo(getpid(), PROC_PIDLISTFDS, 0, fds.data(), fds.size() * sizeof(proc_fdinfo));
    require(bytes > 0 && size_t(bytes) < fds.size() * sizeof(proc_fdinfo), "fd sample");
    std::cout << "elapsed_s=" << seconds << " writes=" << writes << " queries=" << queries
              << " rss_bytes=" << info.resident_size << " fds=" << bytes / sizeof(proc_fdinfo)
              << " physical=" << engine.recordCount() << " live=" << engine.liveRecordCount() << std::endl;
}

void soak(const fs::path& root, int seconds) {
    require(seconds > 0, "positive soak duration");
    const fs::path dir = root / "mixed";
    require(fs::create_directory(dir), "fresh soak directory");
    auto rows = corpus(6000);
    const auto started = Clock::now();
    uint64_t writes = 0;
    std::atomic<uint64_t> queries = 0;
    std::atomic<bool> valid = true;
    {
        auto engine = std::make_shared<SearchEngine>();
        engine->loadRecords(std::vector<FileRecord>(rows));
        auto persistence = storage(dir, engine);
        persistence.attachWAL();
        persistence.flush(1, true);
        // Search and cancellation run concurrently with mutations and compaction.
        // Use separate sessions so cancellation cannot mask lost unrelated results.
        auto reader = [&](std::stop_token stop, uint64_t session) {
            while (!stop.stop_requested()) {
                auto result = engine->query(session == 1 ? "binary" : "hyjy", 100, true, session);
                if (session == 1 && result.size() != 100) valid = false;
                ++queries;
                std::this_thread::sleep_for(10ms);
            }
        };
        std::jthread regular(reader, 1);
        std::jthread cancellable(reader, 2);
        int64_t nextSample = 0;
        while (Clock::now() - started < std::chrono::seconds(seconds)) {
            ++writes;
            engine->cancelSession(2);
            std::vector<SearchEngine::MutationOp> batch;
            for (size_t j = 0; j < 8; ++j) {
                auto& r = rows[(writes * 8 + j) % rows.size()];
                ++r.size;
                ++r.modTime;
                batch.push_back({SearchEngine::MutationOp::UPDATE, key(r), r});
            }
            engine->batchMutate(std::move(batch));
            if (writes % 100 == 0) persistence.flush(writes + 1, true);
            auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - started).count();
            if (elapsed >= nextSample) {
                reportResources(elapsed, writes, queries, *engine);
                nextSample += 30;
            }
            require(valid.load() && engine->liveRecordCount() == rows.size(), "concurrent results");
            std::this_thread::sleep_for(100ms);
        }
        regular.request_stop();
        cancellable.request_stop();
        regular.join();
        cancellable.join();
        persistence.flush(writes + 1, true);
        require(valid.load() && queries > 0, "query sessions");
        reportResources(seconds, writes, queries, *engine);
    }
    auto engine = std::make_shared<SearchEngine>();
    auto persistence = storage(dir, engine);
    require(persistence.load() == writes + 1, "soak cursor");
    engine->completePhase2();
    checkDirectoryMap(*engine);
    require(engine->liveRecordCount() == rows.size(), "soak count");
    for (const auto& r : rows) {
        auto got = engine->getRecord(engine->indexForPath(key(r)));
        require(key(got) == key(r) && got.size == r.size && got.modTime == r.modTime, "soak recovery");
    }
    std::cout << "soak complete pending_writes=0 recovery passed\n";
}
} // namespace

int main(int argc, char** argv) try {
    require(argc == 3 || argc == 4, "usage: driver exercise|reopen|boundaries|unicode|scope|soak A|B [seconds]");
    const std::string action = argv[1], variant = argv[2];
    require(variant == "A" || variant == "B", "variant");
    const auto root = fs::canonical(fs::temp_directory_path());
    require(root.parent_path() == fs::current_path() / ".tmp/qa" &&
            root.filename().string().starts_with("regression."), "isolated TMPDIR");
    const auto dir = root / variant;
    std::cout << action << " fixture=" << variant << std::endl;
    if (action == "exercise") {
        checkEvents(dir, true);
        checkEvents(dir, false);
        compareQueries(dir);
        interruptedSnapshot(dir);
        prepare(dir);
    } else if (action == "reopen") reopen(dir);
    else if (action == "boundaries") boundaries(dir, variant == "B");
    else if (action == "unicode" && variant == "B") unicodeDirectory(dir);
    else if (action == "scope" && variant == "B") scopeRecovery(dir);
    else if (action == "soak" && argc == 4) soak(dir, std::stoi(argv[3]));
    else throw std::runtime_error("invalid action");
    return 0;
} catch (const std::exception& error) {
    std::cerr << "FAIL " << error.what() << '\n';
    return 1;
}
