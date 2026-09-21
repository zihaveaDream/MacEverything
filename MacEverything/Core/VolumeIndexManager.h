#pragma once
#include "ServiceEngine.h"
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

struct VolumeIndexInfo {
    std::string id;
    std::string name;
    std::string mountPath;
    bool online = false;
    bool syncing = false;
    uint32_t recordCount = 0;
    // When known, the .dmg/.sparsebundle backing this mount. Retained offline.
    std::string imagePath;
};

/// Owns durable, independent indexes for removable/mounted volumes. All disk
/// mutations and scans run on one worker; queries can use the cached engines
/// immediately, including indexes whose volume is currently disconnected.
class VolumeIndexManager {
public:
    using VolumeProvider = std::function<std::vector<VolumeIndexInfo>()>;
    using RemoveCallback = std::function<void(bool)>;
    explicit VolumeIndexManager(const ServiceConfig& config,
                                const std::string& storageDirectory,
                                VolumeProvider volumeProvider = {});
    ~VolumeIndexManager();
    VolumeIndexManager(const VolumeIndexManager&) = delete;
    VolumeIndexManager& operator=(const VolumeIndexManager&) = delete;

    /// Set before start(). Called on the background worker.
    std::function<void()> onIndexChanged;
    void start();
    void refreshVolumes();
    void updateConfig(const ServiceConfig& config);
    void rebuildOnlineVolumes();
    /// Permanently remove a disconnected volume's saved index. Mounted or
    /// actively syncing databases are rejected and must be ejected first.
    void removeDatabase(const std::string& id, RemoveCallback completion = {});
    void shutdown();
    std::vector<VolumeIndexInfo> databases();
    std::vector<std::pair<VolumeIndexInfo, std::shared_ptr<SearchEngine>>>
        searchableEngines(const std::string& id = "");

    /// Calling before start() imports before any mounted-volume synchronization.
    /// Unidentifiable disconnected legacy volumes receive a separate archive ID.
    void migrateLegacyRecords(std::shared_ptr<SearchEngine> legacy);

    /// Wait for work already submitted to the serial worker (useful for tests).
    /// Does not wait for future FSEvents delivery.
    void waitForIdle();

private:
    struct State;
    std::shared_ptr<State> state_;
};
