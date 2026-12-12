#pragma once
#include <fstream>
#include "../MacEverything/Core/IndexDurability.h"
#include "../MacEverything/Core/VolumeIndexManager.h"

static void runPersistenceRecoveryTests() {
    std::cout << "\n=== Persistence recovery after snapshot / WAL rename failure ===\n";
    const auto root = fs::temp_directory_path() / ("maceverything_persistence_recovery_" + std::to_string(getpid()));
    fs::remove_all(root);
    auto record = [](const std::string& name, uint64_t size = 1) {
        return FileRecord{name, "/recovery", 1, size, 100};
    };
    auto add = [&](const std::shared_ptr<SearchEngine>& engine, const std::string& name, uint64_t size = 1) {
        engine->updateByPath("/recovery/" + name, record(name, size));
    };
    auto has = [](const std::shared_ptr<SearchEngine>& engine, const std::string& name) {
        return engine->indexForPath("/recovery/" + name) != UINT32_MAX;
    };
    auto sizeOf = [](const std::shared_ptr<SearchEngine>& engine, const std::string& name) {
        const auto index = engine->indexForPath("/recovery/" + name);
        return index == UINT32_MAX ? uint64_t(0) : engine->getRecord(index).size;
    };
    auto makePersistence = [](const std::shared_ptr<SearchEngine>& engine, const std::string& base) {
        return std::make_unique<IndexPersistence>(engine, base + ".bin", base + ".wal",
                                                  base + ".pages", base + ".ptable", base + ".v6");
    };
    IndexMetadata initial;
    initial.lastEventId = 101;
    initial.extra["config_signature"] = "recovery-test";

    for (bool fullCompaction : {false, true}) {
        const auto dir = root / (fullCompaction ? "full" : "normal");
        fs::create_directories(dir);
        const auto base = (dir / "index").string();
        {
            auto engine = std::make_shared<SearchEngine>();
            auto persistence = makePersistence(engine, base);
            persistence->attachWAL();
            for (int i = 0; i < 10; ++i) add(engine, "seed" + std::to_string(i));
            add(engine, "updated", 1);
            persistence->flush(initial, true);
            add(engine, "before_failure");
            add(engine, "updated", 2);
            fs::create_directory(base + ".v6.tmp"); // Deterministic fopen failure; old snapshot stays intact.
            auto failed = initial;
            failed.lastEventId = 202;
            if (fullCompaction) persistence->fullCompact(failed);
            else persistence->flush(failed, true);
            check(persistence->loadedMetadata().lastEventId == 101, "Failed snapshot does not advance metadata");
            check(persistence->activeWALPath() == base + ".wal.new", "Failure retains the active recovery WAL");
            add(engine, "after_failure");
            add(engine, "updated", 3);
            engine->removeByPath("/recovery/seed0");
            if (fullCompaction) persistence->fullCompact(failed);
            else persistence->flush(failed, true);
            add(engine, "after_second_failure");
        }
        {
            auto engine = std::make_shared<SearchEngine>();
            auto persistence = makePersistence(engine, base);
            check(persistence->load("recovery-test") == 101, "Restart uses the last valid snapshot cursor");
            check(has(engine, "before_failure") && has(engine, "after_failure") && has(engine, "after_second_failure"),
                  "Restart replays both canonical and recovery WAL additions");
            check(!has(engine, "seed0") && sizeOf(engine, "updated") == 3,
                  "Newer WAL deletions and updates override the older segment");
            persistence->attachWAL();
            check(persistence->activeWALPath() == base + ".wal.new", "Restart appends to the newest segment");
            add(engine, "after_restart");
            add(engine, "updated", 4);
        }
        {
            auto engine = std::make_shared<SearchEngine>();
            auto persistence = makePersistence(engine, base);
            persistence->load("recovery-test");
            check(has(engine, "after_restart") && sizeOf(engine, "updated") == 4,
                  "A second restart preserves writes made during recovery");
            persistence->attachWAL();
            fs::remove(base + ".v6.tmp");
            auto recovered = initial;
            recovered.lastEventId = 404;
            persistence->flush(recovered, true);
            check(persistence->loadedMetadata().lastEventId == 404, "Successful recovery advances metadata");
            check(persistence->activeWALPath() == base + ".wal" && !fs::exists(base + ".wal.new"),
                  "Successful recovery promotes one live canonical WAL");
            add(engine, "after_recovery");
        }
        {
            auto engine = std::make_shared<SearchEngine>();
            auto persistence = makePersistence(engine, base);
            check(persistence->load("recovery-test") == 404 && has(engine, "after_recovery"),
                  "Canonical WAL remains writable after recovery");
        }
    }

    // A sparse replay may retain its WAL, but its durable cursor must stay
    // at the snapshot until the next forced save.
    {
        const auto dir = root / "sparse";
        fs::create_directories(dir);
        const auto base = (dir / "index").string();
        auto next = initial;
        next.lastEventId = 202;
        {
            auto engine = std::make_shared<SearchEngine>();
            auto persistence = makePersistence(engine, base);
            check(!IndexDurability::sync(*persistence), "No WAL cannot authorize a durable cursor");
            persistence->attachWAL();
            add(engine, "seed");
            check(IndexDurability::commit(*persistence, initial), "Save initial sparse snapshot");
            struct stat before {}, after {};
            stat((base + ".v6").c_str(), &before);
            add(engine, "late");
            check(IndexDurability::commit(*persistence, next, true), "Sparse replay reaches WAL barrier");
            stat((base + ".v6").c_str(), &after);
            check(before.st_ino == after.st_ino && fs::file_size(base + ".wal") > 8 &&
                  persistence->loadedMetadata().lastEventId == 101,
                  "Deferred replay retains base identity, nonempty WAL and old cursor");
        }
        {
            auto engine = std::make_shared<SearchEngine>();
            auto persistence = makePersistence(engine, base);
            check(persistence->load("recovery-test") == 101 && has(engine, "late"),
                  "Deferred changes recover before the next snapshot");
            persistence->attachWAL();
            next.extra["pending_reconcile_paths"] = "9:/recovery";
            check(IndexDurability::commit(*persistence, next, true) &&
                  persistence->loadedMetadata().lastEventId == 202 && fs::file_size(base + ".wal") == 8,
                  "Changed retry paths force a complete snapshot");
            auto updated = next;
            updated.lastEventId = 303;
            fs::create_directory(base + ".v6.checkpoint.tmp");
            check(!IndexDurability::commit(*persistence, updated) &&
                  persistence->loadedMetadata().lastEventId == 202,
                  "Checkpoint write failure cannot publish a later cursor");
            fs::remove(base + ".v6.checkpoint.tmp");
            check(IndexDurability::commit(*persistence, updated), "Checkpoint retry succeeds");
        }
    }

    {
        const auto dir = root / "tail";
        fs::create_directories(dir);
        const auto base = (dir / "index").string();
        {
            auto engine = std::make_shared<SearchEngine>();
            auto persistence = makePersistence(engine, base);
            persistence->attachWAL();
            add(engine, "seed");
            persistence->flush(initial, true);
            add(engine, "valid");
        }
        std::ofstream(base + ".wal", std::ios::app | std::ios::binary).put(1);
        {
            auto engine = std::make_shared<SearchEngine>();
            auto persistence = makePersistence(engine, base);
            check(persistence->load("recovery-test") == 0 && persistence->needsReconciliation() &&
                  has(engine, "seed") && has(engine, "valid"), "Short tail keeps valid prefix for reconciliation");
            persistence->attachWAL();
            check(persistence->activeWALPath() == base + ".wal.new", "Never append beyond a torn canonical entry");
            add(engine, "next");
            auto repaired = initial;
            repaired.lastEventId = 303;
            check(IndexDurability::commit(*persistence, repaired), "Reconciled data commits over the old tail");
        }
        auto engine = std::make_shared<SearchEngine>();
        auto persistence = makePersistence(engine, base);
        check(persistence->load("recovery-test") == 303 && has(engine, "valid") && has(engine, "next"),
              "Valid prefix and recovery writes survive reopening");
    }

    {
        const auto dir = root / "capacity";
        fs::create_directories(dir);
        const auto base = (dir / "index").string();
        auto engine = std::make_shared<SearchEngine>();
        auto persistence = makePersistence(engine, base);
        // Four remaining bytes cannot hold even the smallest removal.
        const auto bytes = IndexWAL::kMaxWALSize - 4;
        std::ofstream(base + ".wal", std::ios::binary).close();
        fs::resize_file(base + ".wal", bytes);
        persistence->attachWAL();
        add(engine, "capacity-failure");
        check(fs::file_size(base + ".wal") == bytes && !IndexDurability::healthy(*persistence) &&
              !IndexDurability::sync(*persistence), "Reject entire oversized entry before writing any bytes");
        check(!IndexDurability::commit(*persistence, initial) && !fs::exists(base + ".v6") &&
              persistence->loadedMetadata().lastEventId == 0, "An append failure blocks the next cursor");
    }

    {
        const auto dir = root / "replaced";
        fs::create_directories(dir);
        const auto base = (dir / "index").string();
        auto engine = std::make_shared<SearchEngine>();
        auto persistence = makePersistence(engine, base);
        persistence->attachWAL();
        add(engine, "seed");
        check(IndexDurability::commit(*persistence, initial), "Base for descriptor identity check");
        add(engine, "detached");
        fs::rename(base + ".wal", base + ".moved");
        fs::copy_file(base + ".moved", base + ".wal");
        check(!IndexDurability::sync(*persistence) && !IndexDurability::healthy(*persistence),
              "A replaced WAL cannot authorize an external volume cursor");
        const auto bytes = fs::file_size(base + ".moved");
        add(engine, "after_failure");
        check(fs::file_size(base + ".moved") == bytes && persistence->loadedMetadata().lastEventId == 101,
              "Failure latches, suppressing appends to an unreachable file");
    }

    {
        const auto dir = root / "two-tails";
        fs::create_directories(dir);
        const auto base = (dir / "index").string();
        {
            auto engine = std::make_shared<SearchEngine>();
            auto persistence = makePersistence(engine, base);
            persistence->attachWAL();
            add(engine, "seed");
            persistence->flush(initial, true);
            add(engine, "canonical");
        }
        {
            IndexWAL recovery;
            check(recovery.open(base + ".wal.new") &&
                  recovery.append(WALOp::Add, "/recovery/new", record("new")),
                  "Construct newer recovery segment");
        }
        std::ofstream(base + ".wal.new", std::ios::app | std::ios::binary).put(1);
        const auto bytes = fs::file_size(base + ".wal.new");
        auto engine = std::make_shared<SearchEngine>();
        auto persistence = makePersistence(engine, base);
        check(persistence->load("recovery-test") == 0 && has(engine, "seed") &&
              has(engine, "canonical") && has(engine, "new"),
              "Damage in the newest segment preserves both valid prefixes");
        persistence->attachWAL();
        add(engine, "blocked");
        check(!IndexDurability::healthy(*persistence) && !IndexDurability::commit(*persistence, initial) &&
              fs::file_size(base + ".wal.new") == bytes &&
              IndexWAL::readAll(base + ".wal").size() == 1,
              "Both segments retained when the newest cannot accept a recoverable append");
        auto repaired = initial;
        repaired.lastEventId = 500;
        repaired.extra["pending_reconcile_paths"] = "9:/recovery";
        engine->removeByPath("/recovery/blocked");
        fs::create_directory(base + ".v6.tmp");
        check(!IndexDurability::recoverAfterReconciliation(*persistence, repaired, [] { return true; }) &&
              !IndexDurability::sync(*persistence) && persistence->loadedMetadata().lastEventId == 101 &&
              fs::file_size(base + ".wal.new") == bytes && IndexWAL::readAll(base + ".wal").size() == 1,
              "Failed replacement leaves the cursor and both inputs intact");
        fs::remove(base + ".v6.tmp");
        int checks = 0;
        check(!IndexDurability::recoverAfterReconciliation(*persistence, repaired, [&] { return ++checks == 1; }) &&
              !IndexDurability::sync(*persistence) && fs::file_size(base + ".wal.new") == bytes &&
              IndexWAL::readAll(base + ".wal").size() == 1,
              "Cancellation after snapshot sync preserves both WAL segments");
        {
            auto interrupted = std::make_shared<SearchEngine>();
            auto reader = makePersistence(interrupted, base);
            check(reader->load("recovery-test") == 0 && reader->loadedMetadata().lastEventId == 0 &&
                  has(interrupted, "canonical") && has(interrupted, "new") && !has(interrupted, "blocked"),
                  "Interrupted recovery forces even legacy readers to reconcile from zero");
        }
        check(IndexDurability::recoverAfterReconciliation(*persistence, repaired, [] { return true; }) &&
              IndexDurability::sync(*persistence) && persistence->loadedMetadata().lastEventId == 101,
              "A successful recovery barrier alone never advances the cursor");
        persistence.reset();
        engine = std::make_shared<SearchEngine>();
        persistence = makePersistence(engine, base);
        check(persistence->load("recovery-test") == 101 && has(engine, "canonical") &&
              has(engine, "new") && persistence->loadedMetadata().extra == repaired.extra,
              "Reopening before cursor publication retains both prefixes and retry paths");
        persistence->attachWAL();
        check(IndexDurability::commit(*persistence, repaired) &&
              persistence->loadedMetadata().lastEventId == 500, "Only a separate checked commit publishes progress");
    }

    for (const auto& suffix : {std::string(".wal"), std::string(".wal.new")}) {
        for (bool future : {false, true}) {
            const auto dir = root / ((future ? "direct-version" : "direct-tail") + suffix);
            fs::create_directories(dir);
            const auto base = (dir / "index").string();
            const uint32_t header[] = {IndexWAL::kMagic, IndexWAL::kVersion + unsigned(future)};
            std::ofstream(base + suffix, std::ios::binary).write(reinterpret_cast<const char*>(header), sizeof(header));
            if (!future) std::ofstream(base + suffix, std::ios::binary | std::ios::app).put(1);
            const auto bytes = fs::file_size(base + suffix);
            auto engine = std::make_shared<SearchEngine>();
            auto persistence = makePersistence(engine, base);
            persistence->attachWAL();
            add(engine, "unverified");
            check(!IndexDurability::sync(*persistence) && !IndexDurability::commit(*persistence, initial) &&
                  !fs::exists(base + ".v6") && fs::exists(base + suffix) && fs::file_size(base + suffix) == bytes,
                  "Direct attachment cannot bypass WAL validation");
        }
        const auto dir = root / ("unknown" + suffix);
        fs::create_directories(dir);
        const auto base = (dir / "index").string();
        const uint32_t header[] = {IndexWAL::kMagic, IndexWAL::kVersion + 1};
        std::ofstream(base + suffix, std::ios::binary).write(reinterpret_cast<const char*>(header), sizeof(header));
        auto engine = std::make_shared<SearchEngine>();
        auto persistence = makePersistence(engine, base);
        persistence->load();
        persistence->attachWAL();
        add(engine, "blocked");
        check(!IndexDurability::needsRecovery(*persistence) && !IndexDurability::sync(*persistence) &&
              !IndexDurability::commit(*persistence, initial) && fs::file_size(base + suffix) == sizeof(header),
              "A future WAL format is preserved without repair or appends");
    }

    {
        const auto dir = root / "empty-new";
        fs::create_directories(dir);
        const auto base = (dir / "index").string();
        std::ofstream(base + ".wal.new").close();
        auto engine = std::make_shared<SearchEngine>();
        auto persistence = makePersistence(engine, base);
        persistence->load();
        persistence->attachWAL();
        check(IndexDurability::needsRecovery(*persistence) && !IndexDurability::sync(*persistence),
              "An empty recovery segment with no canonical WAL requires a full scan");
        fs::rename(base + ".wal.new", base + ".saved");
        fs::create_directory(base + ".wal.new");
        check(!IndexDurability::recoverAfterReconciliation(*persistence, initial, [] { return true; }) &&
              !fs::exists(base + ".v6") && fs::is_directory(base + ".wal.new"),
              "Replacement of the recovery input prevents snapshot publication");
    }

    {
        const auto dir = root / "startup-tail";
        const auto scan = dir / "files";
        fs::create_directories(scan);
        const auto base = (dir / "index").string();
        std::ofstream(scan / "live") << "current";
        {
            auto engine = std::make_shared<SearchEngine>();
            auto persistence = makePersistence(engine, base);
            persistence->attachWAL();
            engine->updateByPath((scan / "live").string(), {"live", scan.string(), 1, 1, 100});
            auto metadata = initial;
            metadata.extra["pending_reconcile_paths"] = std::to_string(scan.string().size()) + ":" + scan.string();
            persistence->flush(metadata, true);
            engine->updateByPath((scan / "live").string(), {"live", scan.string(), 1, 2, 100});
            IndexWAL recovery;
            check(recovery.open(base + ".wal.new") &&
                  recovery.append(WALOp::Update, (scan / "live").string(), {"live", scan.string(), 1, 3, 100}) &&
                  recovery.append(WALOp::Add, (scan / "stale").string(),
                                  FileRecord{"stale", scan.string(), 1, 1, 100}),
                  "Prepare stale recovery rows with an overlapping update");
        }
        std::ofstream(base + ".wal.new", std::ios::app | std::ios::binary).put(1);
        ServiceConfig config;
        config.scanRoots = {scan.string()};
        config.cachePath = dir.string();
        config.contentIndexingEnabled = config.automaticMaintenanceEnabled = config.realtimeMonitoring = false;
        {
            fs::rename(scan, dir / "disconnected");
            ServiceEngine service(config);
            auto done = dispatch_semaphore_create(0);
            service.onIndexChanged = [done] { dispatch_semaphore_signal(done); };
            service.startIncremental(nullptr);
            check(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) == 0,
                  "An unavailable scan root leaves recovery pending");
            auto persistence = service.safePersistence();
            check(persistence && !IndexDurability::sync(*persistence) &&
                  persistence->loadedMetadata().lastEventId == 101 &&
                  persistence->loadedMetadata().extra["pending_reconcile_paths"].find(scan.string()) != std::string::npos &&
                  IndexWAL::readAll(base + ".wal.new").size() == 2 &&
                  IndexWAL::readAll(base + ".wal").size() == 1,
                  "Partial reconciliation cannot retire segments or publish a new cursor");
            for (int option = 0; option < 2; ++option) {
                if (option == 0) config.enablePinyinInitials = false;
                else config.enablePathTrigramIndex = false;
                service.updateConfig(config);
                auto rebuilt = dispatch_semaphore_create(0);
                service.startFullScan([rebuilt](uint32_t, bool) { dispatch_semaphore_signal(rebuilt); });
                const bool finished = dispatch_semaphore_wait(rebuilt,
                    dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) == 0;
                if (!finished) service.shutdown();
                dispatch_release(rebuilt);
                persistence = service.safePersistence();
                check(finished && persistence && !IndexDurability::sync(*persistence) &&
                      IndexDurability::needsRecovery(*persistence) && persistence->loadedMetadata().lastEventId == 101 &&
                      persistence->loadedMetadata().extra["pending_reconcile_paths"].find(scan.string()) != std::string::npos &&
                      IndexWAL::readAll(base + ".wal.new").size() == 2 &&
                      IndexWAL::readAll(base + ".wal").size() == 1,
                      "A search-option rebuild preserves both damaged-recovery inputs and the prior cursor");
                if (!finished) break;
            }
            fs::rename(dir / "disconnected", scan);
            auto retry = dispatch_semaphore_create(0);
            service.startFullScan([retry](uint32_t, bool) { dispatch_semaphore_signal(retry); });
            const bool finished = dispatch_semaphore_wait(retry,
                dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) == 0;
            auto restored = std::make_shared<SearchEngine>();
            auto reader = makePersistence(restored, base);
            reader->load();
            const auto live = restored->indexForPath((scan / "live").string());
            check(finished && persistence && IndexDurability::sync(*persistence) &&
                  !fs::exists(base + ".wal.new") && !reader->needsReconciliation() &&
                  live != UINT32_MAX && restored->getRecord(live).size == 7 &&
                  restored->indexForPath((scan / "stale").string()) == UINT32_MAX,
                  "Reconnecting the root commits the replacement engine after both option changes");
            service.shutdown();
            dispatch_release(retry);
            dispatch_release(done);
        }
        {
            IndexWAL recovery;
            check(recovery.open(base + ".wal.new") &&
                  recovery.append(WALOp::Add, (scan / "stale").string(),
                                  FileRecord{"stale", scan.string(), 1, 1, 100}),
                  "Prepare a fresh torn recovery segment for incremental startup");
        }
        std::ofstream(base + ".wal.new", std::ios::app | std::ios::binary).put(1);
        {
            ServiceEngine service(config);
            auto done = dispatch_semaphore_create(0);
            service.onIndexChanged = [done] { dispatch_semaphore_signal(done); };
            service.startIncremental(nullptr);
            check(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) == 0,
                  "Startup reconciliation finishes after recovery segment damage");
            auto persistence = service.safePersistence();
            check(persistence && IndexDurability::sync(*persistence) &&
                  !fs::exists(base + ".wal.new") && fs::file_size(base + ".wal") == 8,
                  "Full startup reconciliation restores a synced, writable WAL");
            service.safeEngine()->updateByPath((scan / "after_repair").string(),
                                               {"after_repair", scan.string(), 1, 1, 100});
            const auto entries = IndexWAL::readAll(base + ".wal");
            check(entries.size() == 1 && entries.front().fullPath == (scan / "after_repair").string(),
                  "Post-repair writes reach the canonical WAL");
            service.shutdown();
            dispatch_release(done);
        }
        auto engine = std::make_shared<SearchEngine>();
        auto persistence = makePersistence(engine, base);
        persistence->load();
        const auto live = engine->indexForPath((scan / "live").string());
        check(!persistence->needsReconciliation() && live != UINT32_MAX && engine->getRecord(live).size == 7 &&
              engine->indexForPath((scan / "after_repair").string()) != UINT32_MAX &&
              engine->indexForPath((scan / "stale").string()) == UINT32_MAX &&
              persistence->loadedMetadata().extra["pending_reconcile_paths"].empty(),
              "Reopen retains the reconciled directory and clears the completed retry");
    }

    {
        const auto dir = root / "volume-tail";
        const auto disk = dir / "disk";
        const auto storage = dir / "catalog";
        fs::create_directories(disk);
        std::ofstream(disk / "initial") << "initial";
        ServiceConfig config;
        config.scanRoots = {disk.string()};
        config.realtimeMonitoring = false;
        std::atomic<bool> online = true;
        auto provider = [&] {
            std::vector<VolumeIndexInfo> result;
            if (online) result.push_back({"wal-test", "Test", disk.string(), true});
            return result;
        };
        {
            VolumeIndexManager manager(config, storage.string(), provider);
            manager.start();
            manager.waitForIdle();
            manager.shutdown();
        }
        std::string base;
        for (const auto& item : fs::directory_iterator(storage))
            if (item.is_directory()) base = (item.path() / "index").string();
        check(!base.empty(), "Isolated volume has a private database");
        if (base.empty()) return;
        {
            IndexWAL recovery;
            check(recovery.open(base + ".wal.new") &&
                  recovery.append(WALOp::Remove, (disk / "initial").string()),
                  "Prepare a recovery entry for volume CRC damage");
        }
        {
            std::fstream file(base + ".wal.new", std::ios::in | std::ios::out | std::ios::binary);
            file.seekg(-1, std::ios::end);
            const int last = file.get();
            file.seekp(-1, std::ios::end);
            file.put(static_cast<char>(last ^ 1));
        }
        online = false;
        std::ofstream(disk / "new") << "new";
        VolumeIndexManager manager(config, storage.string(), provider);
        manager.start();
        manager.waitForIdle();
        check(fs::exists(base + ".wal.new"), "An offline archive preserves its damaged WAL");
        online = true;
        manager.refreshVolumes();
        manager.waitForIdle();
        manager.shutdown();
        auto engine = std::make_shared<SearchEngine>();
        auto persistence = makePersistence(engine, base);
        persistence->load();
        check(!fs::exists(base + ".wal.new") && !persistence->needsReconciliation() &&
              engine->indexForPath((disk / "initial").string()) != UINT32_MAX &&
              engine->indexForPath((disk / "new").string()) != UINT32_MAX,
              "A complete reconnected volume scan repairs the damaged WAL and persists its diff");
    }

    // A single directory event can generate more than a whole WAL segment.
    // Verify each rotation keeps the old watermark until the caller commits.
    if (!gSkipPerformanceTests) {
        const auto dir = root / "large-directory";
        fs::create_directories(dir);
        const auto base = (dir / "index").string();
        {
            auto engine = std::make_shared<SearchEngine>();
            auto persistence = makePersistence(engine, base);
            auto parent = std::string("/recovery/large");
            for (int i = 0; i < 5; ++i) parent += "/" + std::string(180, 'd');
            std::vector<FileRecord> rows;
            rows.push_back(record("keep"));
            for (uint32_t i = 0; i < 60000; ++i)
                rows.push_back({"entry-" + std::to_string(i), parent, 1, 1, 100});
            engine->loadRecords(std::move(rows));
            persistence->attachWAL();
            check(IndexDurability::commit(*persistence, initial), "Large directory base saved");
            check(IndexDurability::removeDirectory(*persistence, "/recovery/large") &&
                  engine->liveRecordCount() == 1 && has(engine, "keep") &&
                  persistence->loadedMetadata().lastEventId == 101 &&
                  IndexDurability::sync(*persistence), "Rotate during a deletion over 50 MiB");
        }
        auto recovered = std::make_shared<SearchEngine>();
        auto store = makePersistence(recovered, base);
        check(store->load("recovery-test") == 101 && recovered->liveRecordCount() == 1 &&
              has(recovered, "keep"), "Large deletion reopens at prior cursor without resurrecting rows");
    }

    // Snapshot succeeds, but promotion of .new fails because its target is a directory.
    {
        const auto dir = root / "rename";
        fs::create_directories(dir);
        const auto base = (dir / "index").string();
        {
            auto engine = std::make_shared<SearchEngine>();
            auto persistence = makePersistence(engine, base);
            persistence->attachWAL();
            add(engine, "seed");
            persistence->flush(initial, true);
            add(engine, "before_rename_failure");
            fs::rename(base + ".wal", base + ".wal.saved");
            fs::create_directory(base + ".wal");
            auto failed = initial;
            failed.lastEventId = 202;
            persistence->flush(failed, true);
            check(persistence->loadedMetadata().lastEventId == 101, "Failed WAL promotion does not publish metadata");
            add(engine, "after_rename_failure");
            persistence->flush(failed, true);
            add(engine, "after_retry_failure");
        }
        {
            auto engine = std::make_shared<SearchEngine>();
            auto persistence = makePersistence(engine, base);
            persistence->load("recovery-test");
            check(persistence->loadedMetadata().lastEventId == 101,
                  "A failed WAL rename retains the old cursor after restart");
            check(has(engine, "seed") && has(engine, "before_rename_failure") &&
                  has(engine, "after_rename_failure") && has(engine, "after_retry_failure"),
                  "Snapshot plus .new survives a failed WAL rename and subsequent writes");
            persistence->attachWAL();
            add(engine, "restart_during_rename_failure");
            fs::remove(base + ".wal");
            auto recovered = initial;
            recovered.lastEventId = 505;
            persistence->flush(recovered, true);
            check(persistence->loadedMetadata().lastEventId == 505 && !fs::exists(base + ".wal.new"),
                  "Removing the rename obstruction allows recovery without losing the active log");
        }
        {
            auto engine = std::make_shared<SearchEngine>();
            auto persistence = makePersistence(engine, base);
            persistence->load("recovery-test");
            check(has(engine, "restart_during_rename_failure") && has(engine, "after_retry_failure"),
                  "Recovered snapshot retains mutations across multiple failed promotions");
        }
    }
    fs::remove_all(root);
}
