#pragma once
#import "MacSearchBridge.h"
#include "ServiceEngine.h"
#include "VolumeIndexManager.h"
#include "DatabaseQuery.h"
#include <memory>

/// Class extension: Bridge holds a ServiceEngine and forwards all operations.
@interface MacSearchBridge () {
@public
    std::shared_ptr<ServiceEngine> _serviceEngine;
    std::shared_ptr<VolumeIndexManager> _volumeIndexes;
    ServiceConfig _configuration;
    std::mutex _volumeManagerMutex;
    NSMutableArray *_volumeObservers;
    std::atomic<bool> _terminating;
}

- (std::shared_ptr<VolumeIndexManager>)_safeVolumeManager;
- (std::vector<IndexDatabaseSource>)_databaseSources:(NSString *)databaseID;
@end
