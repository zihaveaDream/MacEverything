#pragma once
#include "IndexPersistence.h"
#include "FlatIndexWriter.h"
#include "Logger.h"
#include <filesystem>
#include <memory>

// Copy first, migrate second. The original cache and this durable backup remain
// available if indexing is interrupted or a volume is absent during upgrade.
inline std::shared_ptr<SearchEngine> prepareLegacyIndexMigration(
    const std::string& oldDirectory, const std::string& dataDirectory) {
    namespace fs = std::filesystem;
    std::error_code error;
    const fs::path backup = fs::path(dataDirectory) / "legacy-backup";
    if (!fs::exists(backup / "index.v6") && !fs::exists(backup / "index.bin") &&
        !fs::exists(backup / "index.ptable") && !fs::exists(backup / "index.wal") && !fs::exists(backup / "index.wal.new")) {
        if (!fs::exists(fs::path(oldDirectory) / "index.v6") &&
            !fs::exists(fs::path(oldDirectory) / "index.bin") &&
            !fs::exists(fs::path(oldDirectory) / "index.ptable") &&
            !fs::exists(fs::path(oldDirectory) / "index.wal") &&
            !fs::exists(fs::path(oldDirectory) / "index.wal.new")) return {};
        const fs::path staging = fs::path(dataDirectory) / "legacy-backup.pending";
        fs::create_directories(staging, error);
        if (error) return {};
        for (const char* name : {"index.bin", "index.wal", "index.wal.new", "index.pages", "index.ptable", "index.v6", "index.v6.checkpoint"}) {
            auto source = fs::path(oldDirectory) / name;
            if (!fs::exists(source)) continue;
            fs::copy_file(source, staging / name, fs::copy_options::overwrite_existing, error);
            if (error) return {};
        }
        fs::rename(staging, backup, error);
        if (error) return {};
    }
    // Migration only copies records. Pinyin and path-search indices are not
    // stored in v6 and would be thrown away immediately after this import.
    auto legacy = std::make_shared<SearchEngine>(SearchEngineOptions::compressedMemoryMode());
    const std::string prefix = backup.string() + "/index";
    IndexPersistence persistence(legacy, prefix + ".bin", prefix + ".wal",
        prefix + ".pages", prefix + ".ptable", prefix + ".v6");
    persistence.load();
    if (!legacy->liveRecordCount()) return {};
    const fs::path local = fs::path(dataDirectory) / "local";
    if (!fs::exists(local / "index.v6") && !fs::exists(local / "index.bin")) {
        std::vector<FileRecord> records;
        legacy->forEachRecordInRange(0, legacy->recordCount(),
            [&](uint32_t, const FileRecord& record, const std::string& path) {
                if (record.type && path != "/Volumes" && path.rfind("/Volumes/", 0) != 0)
                    records.push_back(record);
            });
        auto localEngine = std::make_shared<SearchEngine>(SearchEngineOptions::compressedMemoryMode());
        localEngine->loadRecords(std::move(records));
        fs::create_directories(local, error);
        if (!error) {
            IndexMetadata metadata; // cursor zero requests safe reconciliation
            FlatIndexWriter writer((local / "index.v6").string());
            if (!writer.fullRewrite(*localEngine, metadata)) {
                LOG_ERROR("Migration", "Unable to write the local index; the legacy backup is retained for retry");
            }
        }
    }
    return legacy;
}
