#pragma once
#include "MacEverything/Core/VolumeIndexManager.h"

static void runVolumeIndexTests() {
    std::cout << "\n=== Per-volume durable indexes ===\n";
    const auto base = fs::temp_directory_path() / ("maceverything_volumes_" + std::to_string(getpid()));
    fs::remove_all(base);
    fs::create_directories(base / "DiskA" / "folder");
    fs::create_directories(base / "DiskB");
    fs::create_directories(base / "InstallerImage");
    const auto diskA = fs::canonical(base / "DiskA").string();
    const auto diskB = fs::canonical(base / "DiskB").string();
    const auto installerImage = fs::canonical(base / "InstallerImage").string();
    const auto storage = (base / "indexes").string();
    { std::ofstream(diskA + "/keep.txt") << "stable"; }
    { std::ofstream(diskA + "/folder/remove.txt") << "remove me"; }
    { std::ofstream(diskB + "/other.txt") << "other disk"; }
    ServiceConfig config;
    config.scanRoots = {"/Users/example/Documents"}; // external disks index automatically
    config.enablePinyinInitials = false;
    config.enablePathTrigramIndex = false;
    std::mutex volumesMutex;
    const auto imagePath = (base / "installer.dmg").string();
    std::vector<VolumeIndexInfo> volumes {{"uuid-a", "Backup", diskA, true}, {"uuid-b", "Backup", diskB, true},
        {"uuid-installer", "Installer", installerImage, true, false, 0, imagePath}};
    auto provider = [&] {
        std::lock_guard<std::mutex> lock(volumesMutex);
        return volumes;
    };
    auto changeVolumes = [&](std::vector<VolumeIndexInfo> updated) {
        std::lock_guard<std::mutex> lock(volumesMutex);
        volumes = std::move(updated);
    };
    auto waitFor = [&](const std::function<bool()>& predicate) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(12);
        while (!predicate() && std::chrono::steady_clock::now() < until)
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
        return predicate();
    };
    uint32_t expectedA = 0;
    std::string renamed;
    {
        VolumeIndexManager manager(config, storage, provider);
        manager.start();
        manager.waitForIdle();
        auto engines = manager.searchableEngines("uuid-a");
        check(engines.size() == 1, "Volume selection resolves exactly one UUID");
        auto engineA = engines.at(0).second;
        check(manager.databases().size() == 2, "Same-name disks have separate databases");
        check(manager.searchableEngines("uuid-installer").empty(),
              "Mounted installer disk images do not create searchable databases");
        check(!engineA->query("keep.txt").empty(), "First scan stores files from external disk");
        check(engineA->query("other.txt").empty(), "Same-name disk contents remain isolated");
        {
            VolumeIndexManager conflicting(config, storage, provider);
            conflicting.start(); conflicting.waitForIdle();
            check(conflicting.databases().empty(), "A second writer cannot open the same database storage");
            conflicting.shutdown();
        }
        const auto unchangedCount = engineA->recordCount();
        manager.rebuildOnlineVolumes();
        manager.waitForIdle();
        check(engineA->recordCount() == unchangedCount, "Unchanged reconciliation does not append or tombstone records");

        // Use the real device-relative FSEvents stream on an injected temporary
        // root: changes must arrive without asking for another scan.
        { std::ofstream(diskA + "/incremental.txt") << "added incrementally"; }
        check(waitFor([&] { return engineA->indexForPath(diskA + "/incremental.txt") != UINT32_MAX; }),
              "Live FSEvents adds a new file without an explicit rescan");
        fs::remove_all(diskA + "/folder");
        check(waitFor([&] { return engineA->query("remove.txt").empty(); }),
              "Directory deletion removes cached descendants incrementally");
        const auto replacing = diskA + "/replace-tree";
        fs::create_directory(replacing);
        { std::ofstream(replacing + "/former-child.txt") << "previous"; }
        check(waitFor([&] { return engineA->indexForPath(replacing + "/former-child.txt") != UINT32_MAX; }),
              "External volume observes nested file before replacement");
        fs::remove_all(replacing);
        { std::ofstream(replacing) << "same name, now a file"; }
        check(waitFor([&] {
            return engineA->getRecord(engineA->indexForPath(replacing)).type == 1 &&
                   engineA->indexForPath(replacing + "/former-child.txt") == UINT32_MAX;
        }), "Replacing a directory with a regular file retires its entire subtree");

        renamed = fs::canonical(base).string() + "/RenamedDisk";
        fs::rename(diskA, renamed);
        changeVolumes({{"uuid-a", "Renamed", renamed, true}, {"uuid-b", "Backup", diskB, true},
            {"uuid-installer", "Installer", installerImage, true, false, 0, imagePath}});
        manager.refreshVolumes();
        manager.waitForIdle();
        check(manager.searchableEngines("uuid-installer").empty(),
              "A later refresh still ignores mounted installer disk images");
        check(engineA->indexForPath(renamed + "/keep.txt") != UINT32_MAX && engineA->indexForPath(diskA + "/keep.txt") == UINT32_MAX,
              "Reconnecting a renamed disk remaps cached paths by UUID");
        expectedA = engineA->liveRecordCount();
        changeVolumes({{"uuid-b", "Backup", diskB, true}});
        manager.refreshVolumes();
        manager.waitForIdle();
        auto offline = manager.searchableEngines("uuid-a");
        check(!offline.at(0).first.online && offline.at(0).second->liveRecordCount() == expectedA,
              "Ejecting a disk keeps its complete searchable index");
        bool mountedDeleteResult = true;
        manager.removeDatabase("uuid-b", [&](bool success) { mountedDeleteResult = success; });
        manager.waitForIdle();
        check(!mountedDeleteResult && manager.searchableEngines("uuid-b").size() == 1,
              "Mounted database deletion is rejected without losing its index");
        manager.shutdown();
    }
    // Physically remove the injected root as well: startup must never stat and
    // delete offline records or depend on the removable disk for its database.
    fs::remove_all(renamed);
    changeVolumes({});
    {
        VolumeIndexManager manager(config, storage, provider);
        manager.start(); manager.waitForIdle();
        auto offline = manager.searchableEngines("uuid-a");
        check(offline.size() == 1 && !offline[0].first.online && offline[0].second->liveRecordCount() == expectedA,
              "Offline records survive shutdown and restart with the disk absent");
        check(manager.searchableEngines().size() == 2, "Default search includes every offline database");
        bool offlineDeleteResult = false;
        manager.removeDatabase("uuid-b", [&](bool success) { offlineDeleteResult = success; });
        manager.waitForIdle();
        check(offlineDeleteResult && manager.searchableEngines("uuid-b").empty() &&
              manager.searchableEngines().size() == 1,
              "Disconnected database can be removed from the catalog and search set");
        manager.shutdown();
    }
    fs::create_directories(renamed);
    { std::ofstream(renamed + "/replacement.txt") << "a different physical disk"; }
    changeVolumes({{"uuid-replacement", "Renamed", renamed, true}});
    {
        VolumeIndexManager manager(config, storage, provider);
        manager.start(); manager.waitForIdle();
        auto oldDisk = manager.searchableEngines("uuid-a").at(0);
        auto newDisk = manager.searchableEngines("uuid-replacement").at(0);
        check(manager.searchableEngines("uuid-b").empty(),
              "Deleted disconnected database stays deleted after restart");
        check(!oldDisk.first.online && oldDisk.second->liveRecordCount() == expectedA &&
              !newDisk.second->query("replacement.txt").empty() && newDisk.second->query("keep.txt").empty(),
              "Reusing the exact mount name for a different UUID never merges databases");
        manager.shutdown();
    }
    changeVolumes({{"uuid-imposter", "LegacyBackup", "/Volumes/LegacyBackup", true}});
    const auto migrationStorage = (base / "migration").string();
    auto legacy = std::make_shared<SearchEngine>();
    FileRecord old {};
    old.path = "/Volumes/LegacyBackup"; old.name = "legacy-file.txt"; old.type = 1; old.size = 7;
    legacy->addRecord(std::move(old));
    {
        VolumeIndexManager manager(config, migrationStorage, provider);
        manager.migrateLegacyRecords(legacy);
        manager.start(); manager.waitForIdle();
        auto archived = manager.searchableEngines("legacy-/Volumes/LegacyBackup");
        check(archived.size() == 1 && !archived[0].second->query("legacy-file").empty(),
              "Migration preserves a disconnected legacy disk without inventing its UUID");
        check(manager.searchableEngines("uuid-imposter").at(0).second->query("legacy-file").empty(),
              "An unidentified offline archive does not merge with a same-name UUID disk");
        archived[0].second->removeByPath("/Volumes/LegacyBackup/legacy-file.txt");
        manager.shutdown();
    }
    {
        VolumeIndexManager manager(config, migrationStorage, provider);
        manager.migrateLegacyRecords(legacy);
        manager.start(); manager.waitForIdle();
        check(manager.searchableEngines("legacy-/Volumes/LegacyBackup").at(0).second->query("legacy-file").empty(),
              "Durable migration marker prevents deleted legacy files reappearing");
        manager.shutdown();
    }
    fs::remove_all(base);
}
