#pragma once
#include "MacEverything/Core/IndexStorageMigration.h"

static void runIndexStorageMigrationTests() {
    const auto root = "/tmp/me-migration-" + std::to_string(getpid());
    fs::remove_all(root);
    const auto old = root + "/cache";
    const auto data = root + "/data";
    fs::create_directories(old);
    auto engine = std::make_shared<SearchEngine>();
    std::vector<FileRecord> records;
    for (const auto& path : {"/Users/example", "/Volumes/Archive", "/Volumes/Archive/subfolder", "/VolumesBackup"}) {
        FileRecord record; record.name = "kept.txt"; record.path = path; record.type = 1;
        records.push_back(record);
    }
    engine->loadRecords(std::move(records));
    IndexMetadata meta; meta.lastEventId = 100;
    FlatIndexWriter writer(old + "/index.v6");
    check(writer.fullRewrite(*engine, meta), "migration fixture snapshot saved");
    auto legacy = prepareLegacyIndexMigration(old, data);
    check(legacy && legacy->liveRecordCount() == 4, "migration keeps all old records for disk archive import");
    check(fs::exists(old + "/index.v6") && fs::exists(data + "/legacy-backup/index.v6"),
          "migration keeps both original cache and a durable backup");
    SearchEngine local;
    FlatIndexWriter localReader(data + "/local/index.v6");
    IndexMetadata migratedMeta;
    check(localReader.load(local, &migratedMeta) && local.liveRecordCount() == 2,
          "local database excludes mounted disk records with component boundaries");
    check(migratedMeta.lastEventId == 0, "migrated local database requests reconciliation");
    auto localTime = fs::last_write_time(data + "/local/index.v6");
    legacy = prepareLegacyIndexMigration(old, data);
    check(fs::last_write_time(data + "/local/index.v6") == localTime,
          "repeated migration does not overwrite the established local database");
    const auto walOnly = root + "/wal-cache";
    fs::create_directories(walOnly);
    {
        IndexWAL wal;
        wal.open(walOnly + "/index.wal");
        FileRecord record; record.name = "offline-only.txt"; record.path = "/Volumes/Unplugged"; record.type = 1;
        wal.append(WALOp::Add, "/Volumes/Unplugged/offline-only.txt", record);
    }
    auto walRecovered = prepareLegacyIndexMigration(walOnly, root + "/wal-data");
    check(walRecovered && walRecovered->query("offline-only").size() == 1,
          "migration recovers offline records from a WAL-only legacy cache");
    fs::remove_all(root);
}
