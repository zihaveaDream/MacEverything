#pragma once

static void runPersistentCheckpointTests() {
    std::string dir = "/tmp/me-checkpoints-" + std::to_string(getpid());
    fs::remove_all(dir);
    fs::create_directories(dir);
    auto makePersistence = [&](std::shared_ptr<SearchEngine> engine) {
        return std::make_unique<IndexPersistence>(engine, dir + "/index.bin", dir + "/index.wal",
            dir + "/index.pages", dir + "/index.ptable", dir + "/index.v6");
    };
    {
        auto engine = std::make_shared<SearchEngine>();
        auto persistence = makePersistence(engine);
        persistence->attachWAL();
        FileRecord r; r.name = "offline.txt"; r.path = "/Volumes/Archive"; r.type = 1;
        engine->addRecord(std::move(r));
        IndexMetadata meta; meta.lastEventId = 100; meta.extra["config_signature"] = "same-settings";
        persistence->flush(meta, true);
    }
    struct stat initial {}, after {};
    stat((dir + "/index.v6").c_str(), &initial);
    {
        auto engine = std::make_shared<SearchEngine>();
        auto persistence = makePersistence(engine);
        check(persistence->load("same-settings") == 100, "saved configuration signature matches on restart");
        persistence->attachWAL();
        persistence->flush(200, true);
        stat((dir + "/index.v6").c_str(), &after);
        check(initial.st_ino == after.st_ino && initial.st_mtimespec.tv_sec == after.st_mtimespec.tv_sec &&
            initial.st_mtimespec.tv_nsec == after.st_mtimespec.tv_nsec,
            "cursor-only flush does not rewrite the index snapshot");
    }
    {
        auto engine = std::make_shared<SearchEngine>();
        auto persistence = makePersistence(engine);
        check(persistence->load("same-settings") == 200, "cursor-only checkpoint survives restart");
        check(engine->query("offline").size() == 1, "offline records stay searchable");
        persistence->attachWAL();
        FileRecord r; r.name = "added.txt"; r.path = "/Volumes/Archive"; r.type = 1;
        engine->addRecord(std::move(r));
        persistence->flush(300, true);
    }
    {
        auto engine = std::make_shared<SearchEngine>();
        auto persistence = makePersistence(engine);
        check(persistence->load("same-settings") == 300, "compaction retains the loaded configuration signature");
        check(engine->liveRecordCount() == 2, "compaction retains both indexed files");
    }
    {
        auto engine = std::make_shared<SearchEngine>();
        auto persistence = makePersistence(engine);
        check(persistence->load("changed-settings") == 0 && persistence->needsReconciliation(),
              "configuration change requests reconciliation");
        check(engine->liveRecordCount() == 2 && fs::exists(dir + "/index.v6"),
              "configuration change preserves old records and their durable database");
    }
    // A corrupt checkpoint must fall back to the snapshot cursor, never a forged cursor.
    { std::ofstream checkpoint(dir + "/index.v6.checkpoint", std::ios::binary | std::ios::trunc); checkpoint << "broken"; }
    {
        auto engine = std::make_shared<SearchEngine>();
        auto persistence = makePersistence(engine);
        check(persistence->load("same-settings") == 300, "corrupt cursor checkpoint safely falls back to base metadata");
    }
    fs::remove_all(dir);
}
