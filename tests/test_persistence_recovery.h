#pragma once
#include <fstream>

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
