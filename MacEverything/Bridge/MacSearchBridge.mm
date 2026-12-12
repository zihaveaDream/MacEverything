#import "MacSearchBridge_Internal.h"
#import "MacSearchBridge+Content.h"
#include "PathUtils.h"
#include "Logger.h"
#include "HighlightHintExtractor.h"
#include "IndexStorageMigration.h"
#import <AppKit/AppKit.h>
#include <algorithm>
#include <limits>
#include <sys/mount.h>

static std::vector<std::string> NSStringArrayToVector(NSArray<NSString *> *array) {
    std::vector<std::string> result;
    result.reserve(array.count);
    for (NSString *item in array) {
        if (item.length == 0) continue;
        result.emplace_back([item UTF8String]);
    }
    return result;
}

@interface MEFileResult ()
- (instancetype)initWithName:(NSString *)name path:(NSString *)path type:(uint8_t)type
                        size:(uint64_t)size modTime:(time_t)modTime databaseID:(NSString *)databaseID
                databaseName:(NSString *)databaseName online:(BOOL)online;
@end

@interface MEIndexDatabase ()
@property (nonatomic, readwrite) NSString *identifier;
@property (nonatomic, readwrite) NSString *name;
@property (nonatomic, readwrite) NSString *mountPath;
@property (nonatomic, readwrite) NSString *imagePath;
@property (nonatomic, readwrite) BOOL online;
@property (nonatomic, readwrite) uint32_t recordCount;
@property (nonatomic, readwrite) BOOL syncing;
@end
@implementation MEIndexDatabase
@end

static ServiceConfig localConfiguration(ServiceConfig config) {
    config.hardExcludedPaths.push_back("/Volumes");
    config.hardExcludedPaths.push_back(PathUtils::getDefaultDataPath());
    config.scanRoots.erase(std::remove_if(config.scanRoots.begin(), config.scanRoots.end(),
        [](const std::string& root) { return root == "/Volumes" || root.rfind("/Volumes/", 0) == 0; }),
        config.scanRoots.end());
    if (config.scanRoots.empty()) config.scanRoots = {"/dev/null"};
    config.scanRoot = config.scanRoots.front();
    config.cachePath = PathUtils::getDefaultDataPath() + "/local";
    return config;
}

@implementation MEFileResult

- (instancetype)initWithName:(NSString *)name
                        path:(NSString *)path
                        type:(uint8_t)type
                        size:(uint64_t)size
                     modTime:(time_t)modTime {
    return [self initWithName:name path:path type:type size:size modTime:modTime
                   databaseID:@"local" databaseName:NSLocalizedString(@"This Mac", nil) online:YES];
}

- (instancetype)initWithName:(NSString *)name path:(NSString *)path type:(uint8_t)type
                        size:(uint64_t)size modTime:(time_t)modTime databaseID:(NSString *)databaseID
                databaseName:(NSString *)databaseName online:(BOOL)online {
    self = [super init];
    if (self) {
        _name = [name copy];
        _path = [path copy];
        _type = type;
        _size = size;
        _modTime = modTime;
        _databaseID = [databaseID copy];
        _databaseName = [databaseName copy];
        _online = online;
    }
    return self;
}

@end

@implementation MEContentResult

- (instancetype)initWithFileName:(NSString *)fileName
                        filePath:(NSString *)filePath
                         snippet:(NSString *)snippet
                     matchOffset:(uint32_t)matchOffset
                        fileType:(uint8_t)fileType {
    self = [super init];
    if (self) {
        _fileName = [fileName copy];
        _filePath = [filePath copy];
        _snippet = [snippet copy];
        _matchOffset = matchOffset;
        _fileType = fileType;
    }
    return self;
}

@end

@implementation MEHighlightHint

- (instancetype)initWithText:(NSString *)text
                       field:(uint8_t)field
                   matchMode:(uint8_t)matchMode
               caseSensitive:(BOOL)caseSensitive {
    self = [super init];
    if (self) {
        _text = [text copy];
        _field = field;
        _matchMode = matchMode;
        _caseSensitive = caseSensitive;
    }
    return self;
}

@end

@implementation MacSearchBridge

+ (instancetype)shared {
    static MacSearchBridge *instance = nil;
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        instance = [[MacSearchBridge alloc] init];
    });
    return instance;
}

+ (void)initializeLogger {
    std::string logDir = PathUtils::getDefaultLogPath();
#ifdef DEBUG
    me::Logger::instance().init(logDir, me::LogLevel::Debug);
#else
    me::Logger::instance().init(logDir, me::LogLevel::Info);
#endif
    LOG_INFO("App", "Logger initialized");
}

+ (void)logMessage:(NSString *)message level:(int)level module:(NSString *)module {
    me::LogLevel lvl;
    switch (level) {
        case 0:  lvl = me::LogLevel::Debug; break;
        case 1:  lvl = me::LogLevel::Info;  break;
        case 2:  lvl = me::LogLevel::Warn;  break;
        case 3:  lvl = me::LogLevel::Error; break;
        default: lvl = me::LogLevel::Info;  break;
    }
    me::Logger::instance().log(lvl, [module UTF8String], [message UTF8String]);
}

+ (NSString *)logFilePath {
    auto path = me::Logger::instance().getLogFilePath();
    return [NSString stringWithUTF8String:path.c_str()];
}

- (instancetype)init {
    self = [super init];
    if (self) {
        ServiceConfig config;
        config.scanRoot = "/";
        config.scanRoots = {"/"};
        config.cachePath = PathUtils::getDefaultDataPath() + "/local";
        config.logPath = PathUtils::getDefaultLogPath();
        config.httpPort = 19860;
        _configuration = config;
        _serviceEngine = std::make_shared<ServiceEngine>(localConfiguration(config));
        _volumeObservers = [NSMutableArray array];
        __weak MacSearchBridge *weakSelf = self;
        for (NSNotificationName name in @[NSWorkspaceDidMountNotification, NSWorkspaceDidUnmountNotification,
                                         NSWorkspaceDidRenameVolumeNotification]) {
            id observer = [[[NSWorkspace sharedWorkspace] notificationCenter]
                addObserverForName:name object:nil queue:[NSOperationQueue mainQueue]
                usingBlock:^(NSNotification *) {
                    MacSearchBridge *strongSelf = weakSelf;
                    if (!strongSelf) return;
                    auto manager = [strongSelf _safeVolumeManager];
                    if (manager) manager->refreshVolumes();
                }];
            [_volumeObservers addObject:observer];
        }

        // Pre-install admin callbacks so HttpServer has them when auto-started
        [self _installAdminCallbacks];
    }
    return self;
}

- (void)updateConfigurationWithScanRoots:(NSArray<NSString *> *)scanRoots
                           excludedPaths:(NSArray<NSString *> *)excludedPaths
                        excludedPatterns:(NSArray<NSString *> *)excludedPatterns
                            contentRoots:(NSArray<NSString *> *)contentRoots
                     contentExcludedPaths:(NSArray<NSString *> *)contentExcludedPaths
                           includeHidden:(BOOL)includeHidden
                           includeSystem:(BOOL)includeSystem
                 includeAppBundleContents:(BOOL)includeAppBundleContents
                       realtimeMonitoring:(BOOL)realtimeMonitoring
                   contentIndexingEnabled:(BOOL)contentIndexingEnabled
              automaticMaintenanceEnabled:(BOOL)automaticMaintenanceEnabled
                     enablePinyinInitials:(BOOL)enablePinyinInitials
             enablePathSearchAcceleration:(BOOL)enablePathSearchAcceleration
                                 httpPort:(uint16_t)httpPort {
    ServiceConfig config;
    config.scanRoots = NSStringArrayToVector(scanRoots);
    config.scanRoot = config.scanRoots.empty() ? "/" : config.scanRoots.front();
    config.excludedPaths = NSStringArrayToVector(excludedPaths);
    config.excludedPatterns = NSStringArrayToVector(excludedPatterns);
    config.contentRoots = NSStringArrayToVector(contentRoots);
    config.contentExcludedPaths = NSStringArrayToVector(contentExcludedPaths);
    config.cachePath = PathUtils::getDefaultDataPath() + "/local";
    config.logPath = PathUtils::getDefaultLogPath();
    config.httpPort = httpPort;
    config.includeHidden = includeHidden;
    config.includeSystem = includeSystem;
    config.includeAppBundleContents = includeAppBundleContents;
    config.realtimeMonitoring = realtimeMonitoring;
    config.contentIndexingEnabled = contentIndexingEnabled;
    config.automaticMaintenanceEnabled = automaticMaintenanceEnabled;
    config.enablePinyinInitials = enablePinyinInitials;
    config.enablePathTrigramIndex = enablePathSearchAcceleration;
    {
        std::lock_guard<std::mutex> lock(_volumeManagerMutex);
        _configuration = config;
    }
    _serviceEngine->updateConfig(localConfiguration(config));
    auto manager = [self _safeVolumeManager];
    if (manager) {
        config.excludedPaths.erase(std::remove(config.excludedPaths.begin(), config.excludedPaths.end(), "/Volumes"), config.excludedPaths.end());
        manager->updateConfig(config);
    }
}

- (std::shared_ptr<VolumeIndexManager>)_safeVolumeManager {
    std::lock_guard<std::mutex> lock(_volumeManagerMutex);
    return _volumeIndexes;
}

- (void)_startVolumeIndexes {
    if (_terminating.load() || [self _safeVolumeManager]) return;
    ServiceConfig config;
    {
        std::lock_guard<std::mutex> lock(_volumeManagerMutex);
        config = _configuration;
    }
    // /Volumes was a blanket exclusion in older defaults. Specific per-disk
    // exclusions still apply; each newly discovered disk now has its own index.
    config.excludedPaths.erase(std::remove(config.excludedPaths.begin(), config.excludedPaths.end(), "/Volumes"), config.excludedPaths.end());
    auto manager = std::make_shared<VolumeIndexManager>(config, PathUtils::getDefaultDataPath() + "/volumes");
    __weak MacSearchBridge *weakSelf = self;
    manager->onIndexChanged = [weakSelf] {
        dispatch_async(dispatch_get_main_queue(), ^{
            MacSearchBridge *s = weakSelf;
            if (s.onIndexChanged) s.onIndexChanged();
        });
    };
    NSString *catalogPath = [NSString stringWithUTF8String:(PathUtils::getDefaultDataPath() + "/volumes/catalog.plist").c_str()];
    NSDictionary *catalog = [NSDictionary dictionaryWithContentsOfFile:catalogPath];
    const auto localSnapshot = PathUtils::getDefaultDataPath() + "/local/index.v6";
    if (![catalog[@"legacyMigrationComplete"] boolValue] || !std::filesystem::exists(localSnapshot)) {
        auto legacy = prepareLegacyIndexMigration(PathUtils::getDefaultCachePath(), PathUtils::getDefaultDataPath());
        if (legacy) manager->migrateLegacyRecords(legacy);
    }
    {
        std::lock_guard<std::mutex> lock(_volumeManagerMutex);
        if (_terminating.load()) return;
        manager->start();
        _volumeIndexes = manager;
    }
}

// ═══════════════════════════════════════════════════════
//  State properties — forward to ServiceEngine
// ═══════════════════════════════════════════════════════

- (BOOL)isScanning {
    return _serviceEngine->isScanning();
}

- (BOOL)isMonitoring {
    return _serviceEngine->isMonitoring();
}

- (BOOL)isSyncing {
    if (_serviceEngine->isSyncing()) return YES;
    auto manager = [self _safeVolumeManager];
    if (manager) for (const auto& database : manager->databases()) if (database.syncing) return YES;
    return NO;
}

// ═══════════════════════════════════════════════════════
//  Lifecycle — forward to ServiceEngine, wrap callbacks to main queue
// ═══════════════════════════════════════════════════════

- (void)_installCallbacks {
    __weak MacSearchBridge *weakSelf = self;

    _serviceEngine->onScanProgress = [weakSelf](uint64_t scanned, uint64_t dirs) {
        MacSearchBridge *s = weakSelf;
        if (!s) return;
        dispatch_async(dispatch_get_main_queue(), ^{
            if (s.onScanProgress) s.onScanProgress(scanned, dirs);
        });
    };
    _serviceEngine->onIndexChanged = [weakSelf]() {
        MacSearchBridge *s = weakSelf;
        if (!s) return;
        dispatch_async(dispatch_get_main_queue(), ^{
            if (s.onIndexChanged) s.onIndexChanged();
        });
    };
    _serviceEngine->onContentIndexProgress = [weakSelf](uint64_t indexed, uint64_t total) {
        MacSearchBridge *s = weakSelf;
        if (!s) return;
        dispatch_async(dispatch_get_main_queue(), ^{
            if (s.onContentIndexProgress) s.onContentIndexProgress((uint32_t)indexed, (uint32_t)total);
        });
    };
    _serviceEngine->onContentIndexComplete = [weakSelf](uint32_t totalIndexed) {
        MacSearchBridge *s = weakSelf;
        if (!s) return;
        dispatch_async(dispatch_get_main_queue(), ^{
            if (s.onContentIndexComplete) s.onContentIndexComplete(totalIndexed);
        });
    };
}

- (void)startScanFrom:(NSString *)rootPath
           completion:(void (^)(uint32_t totalRecords))completion {
    [self _installCallbacks];
    auto manager = [self _safeVolumeManager];
    if (manager) manager->rebuildOnlineVolumes();
    __weak MacSearchBridge *weakSelf = self;
    _serviceEngine->startFullScan([weakSelf, completion](uint32_t, bool) {
        dispatch_async(dispatch_get_main_queue(), ^{
            MacSearchBridge *s = weakSelf;
            if (completion) completion(s ? [s liveRecordCount] : 0);
        });
    });
}

- (void)startIncrementalFrom:(NSString *)rootPath
                   cachePath:(NSString *)cachePath
                     walPath:(NSString *)walPath
                  completion:(void (^)(uint32_t totalRecords, BOOL didFullScan))completion {
    [self _installCallbacks];
    // The local cache is the launch-critical database. Loading archived volume
    // indexes first made an otherwise sub-second local restore wait behind every
    // disconnected DMG/external-disk database.
    __weak MacSearchBridge *weakSelf = self;
    _serviceEngine->startIncremental([weakSelf, completion](uint32_t count, bool didFullScan) {
        dispatch_async(dispatch_get_main_queue(), ^{
            if (completion) completion(count, didFullScan);
        });
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            MacSearchBridge *s = weakSelf;
            if (s) [s _startVolumeIndexes];
        });
    });
}

- (void)compactIndex {
    _serviceEngine->compactIndex();
}

- (void)_installAdminCallbacks {
    HttpServer::AdminCallbacks callbacks;

    callbacks.onRebuildIndex = [] {
        dispatch_async(dispatch_get_main_queue(), ^{
            [[NSNotificationCenter defaultCenter]
                postNotificationName:@"rebuildIndex" object:nil];
        });
    };

    __weak MacSearchBridge *weakSelf = self;
    callbacks.onRebuildContentIndex = [weakSelf] {
        MacSearchBridge *strongSelf = weakSelf;
        if (!strongSelf) return;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            strongSelf->_serviceEngine->rebuildContentIndex();
        });
    };

    callbacks.onSetContentConfig = [weakSelf](const std::vector<std::string>& exts, uint64_t maxSize) {
        MacSearchBridge *strongSelf = weakSelf;
        if (!strongSelf) return;
        auto ci = strongSelf->_serviceEngine->safeContentIndex();
        if (!ci) return;
        ci->setExtensions(exts);
        ci->setMaxFileSize(maxSize);
    };

    callbacks.onGetContentExtensions = [weakSelf]() -> std::vector<std::string> {
        MacSearchBridge *strongSelf = weakSelf;
        if (!strongSelf) return {};
        auto ci = strongSelf->_serviceEngine->safeContentIndex();
        if (!ci) return {};
        return ci->getExtensions();
    };

    callbacks.onGetContentMaxFileSize = [weakSelf]() -> uint64_t {
        MacSearchBridge *strongSelf = weakSelf;
        if (!strongSelf) return 0;
        auto ci = strongSelf->_serviceEngine->safeContentIndex();
        if (!ci) return 0;
        return ci->getMaxFileSize();
    };

    callbacks.onGetDatabases = [weakSelf]() -> std::vector<IndexDatabaseSource> {
        MacSearchBridge *strongSelf = weakSelf;
        return strongSelf ? [strongSelf _databaseSources:@""] : std::vector<IndexDatabaseSource>{};
    };
    _serviceEngine->adminCallbacks = std::move(callbacks);
}

- (void)startHttpServer:(uint16_t)port {
    [self _installAdminCallbacks];
    _serviceEngine->startHttpServer(port);
}

- (void)stopHttpServer {
    _serviceEngine->stopHttpServer();
}

- (void)prepareForTermination {
    _terminating.store(true);
    for (id observer in _volumeObservers) [[[NSWorkspace sharedWorkspace] notificationCenter] removeObserver:observer];
    [_volumeObservers removeAllObjects];
    auto manager = [self _safeVolumeManager];
    if (manager) manager->shutdown();
    _serviceEngine->shutdown();
    LOG_INFO("Logger", "=== Log session ended ===");
    me::Logger::instance().shutdown();
}

- (void)stopMonitoring {
    // ServiceEngine's stopMonitoring is private; it's called internally during shutdown.
    // For external callers (e.g., before a manual rescan), we don't need this.
    // The Bridge's public API includes stopMonitoring but it's not commonly used externally.
    // For compatibility, this is a no-op — monitoring is managed by ServiceEngine lifecycle.
}

- (void)rescanSubtree:(NSString *)dirPath {
    _serviceEngine->rescanSubtree(std::string([dirPath UTF8String]));
}

// ═══════════════════════════════════════════════════════
//  Query methods — type conversion layer
// ═══════════════════════════════════════════════════════

- (NSArray<NSNumber *> *)queryIndices:(NSString *)keyword
                           maxResults:(uint32_t)maxResults {
    auto engine = _serviceEngine->safeEngine();
    if (!engine) return @[];

    std::string key([keyword UTF8String]);
    auto indices = engine->query(key, maxResults);

    NSMutableArray<NSNumber *> *result = [NSMutableArray arrayWithCapacity:indices.size()];
    for (uint32_t idx : indices) {
        [result addObject:@(idx)];
    }
    return result;
}

- (NSArray<MEFileResult *> *)recordsAtIndices:(NSArray<NSNumber *> *)indices {
    auto engine = _serviceEngine->safeEngine();
    if (!engine) return @[];

    std::vector<uint32_t> idxVec;
    idxVec.reserve(indices.count);
    for (NSNumber *num in indices) {
        idxVec.push_back([num unsignedIntValue]);
    }

    NSMutableArray<MEFileResult *> *results = [NSMutableArray arrayWithCapacity:indices.count];
    engine->forEachRecordWithPath(idxVec, [&](uint32_t, const FileRecord& r, const std::string& path) {
        NSString *nsName = [NSString stringWithUTF8String:r.name.c_str()];
        NSString *nsPath = [NSString stringWithUTF8String:path.c_str()];
        if (!nsName || !nsPath) return;
        [results addObject:[[MEFileResult alloc] initWithName:nsName
                                                        path:nsPath
                                                        type:r.type
                                                        size:r.size
                                                     modTime:r.modTime]];
    });
    return results;
}

- (NSArray<NSNumber *> *)recentIndices:(uint32_t)count {
    auto engine = _serviceEngine->safeEngine();
    if (!engine) return @[];

    auto indices = engine->recentIndices(count);

    NSMutableArray<NSNumber *> *result = [NSMutableArray arrayWithCapacity:indices.size()];
    for (uint32_t idx : indices) {
        [result addObject:@(idx)];
    }
    return result;
}

- (std::vector<IndexDatabaseSource>)_databaseSources:(NSString *)databaseID {
    std::vector<IndexDatabaseSource> sources;
    if (!databaseID.length || [databaseID isEqualToString:@"local"]) {
        sources.push_back({"local", [NSLocalizedString(@"This Mac", nil) UTF8String], "/", true,
            _serviceEngine->isScanning() || _serviceEngine->isSyncing(), _serviceEngine->safeEngine()});
    }
    auto manager = [self _safeVolumeManager];
    if (manager && ![databaseID isEqualToString:@"local"]) {
        for (const auto& [info, engine] : manager->searchableEngines([databaseID UTF8String])) {
            auto displayName = info.name;
            if (info.id.rfind("legacy-", 0) == 0) displayName += " · " + std::string([NSLocalizedString(@"Legacy index", nil) UTF8String]);
            sources.push_back({info.id, displayName, info.mountPath, info.online, info.syncing, engine});
        }
    }
    return sources;
}

- (NSArray<MEIndexDatabase *> *)indexDatabases {
    NSMutableArray<MEIndexDatabase *> *databases = [NSMutableArray array];
    std::map<std::string, std::string> imagePaths;
    auto manager = [self _safeVolumeManager];
    if (manager) for (const auto& info : manager->databases()) imagePaths[info.id] = info.imagePath;
    for (const auto& source : [self _databaseSources:@""]) {
        MEIndexDatabase *database = [[MEIndexDatabase alloc] init];
        database.identifier = [NSString stringWithUTF8String:source.id.c_str()];
        database.name = [NSString stringWithUTF8String:source.name.c_str()];
        database.mountPath = [NSString stringWithUTF8String:source.mountPath.c_str()];
        database.imagePath = [NSString stringWithUTF8String:imagePaths[source.id].c_str()];
        database.online = source.online;
        database.syncing = source.syncing;
        database.recordCount = source.engine ? source.engine->liveRecordCount() : 0;
        [databases addObject:database];
    }
    return databases;
}

- (void)deleteIndexDatabase:(NSString *)databaseID
                 completion:(void (^)(BOOL success))completion {
    auto manager = [self _safeVolumeManager];
    if (!manager || databaseID.length == 0 || [databaseID isEqualToString:@"local"]) {
        dispatch_async(dispatch_get_main_queue(), ^{ completion(NO); });
        return;
    }
    std::string identifier(databaseID.UTF8String ?: "");
    void (^result)(BOOL) = [completion copy];
    manager->removeDatabase(identifier, [result](bool success) {
        dispatch_async(dispatch_get_main_queue(), ^{ result(success ? YES : NO); });
    });
}

- (BOOL)isDatabaseAvailable:(NSString *)databaseID {
    if ([databaseID isEqualToString:@"local"]) return YES;
    for (const auto& source : [self _databaseSources:databaseID]) {
        if (!source.online || source.id.rfind("legacy-", 0) == 0) return NO;
        NSString *path = [NSString stringWithUTF8String:source.mountPath.c_str()];
        if (source.id.rfind("source-", 0) == 0) {
            struct statfs mounted {};
            return statfs(source.mountPath.c_str(), &mounted) == 0 &&
                source.id == "source-" + std::string(mounted.f_mntfromname);
        }
        NSString *uuid = nil;
        [[NSURL fileURLWithPath:path] getResourceValue:&uuid forKey:NSURLVolumeUUIDStringKey error:nil];
        return [uuid isEqualToString:databaseID];
    }
    return NO;
}

static NSArray<MEFileResult *> *bridgeDatabaseResults(const std::vector<DatabaseFileResult>& rows) {
    NSMutableArray<MEFileResult *> *results = [NSMutableArray arrayWithCapacity:rows.size()];
    // Keep at most one directory and source translation. The owning C++
    // vector is immutable for this synchronous call, including all views below.
    const DatabaseFileResult *previous = nullptr;
    NSString *database = nil, *databaseName = nil, *parent = nil;
    for (const auto& row : rows) {
        const auto& r = row.record;
        if (!previous || previous->databaseID != row.databaseID || previous->databaseName != row.databaseName) {
            database = [NSString stringWithUTF8String:row.databaseID.c_str()];
            databaseName = [NSString stringWithUTF8String:row.databaseName.c_str()];
        }
        if (!previous || previous->record.path != r.path)
            parent = [NSString stringWithUTF8String:r.path.c_str()];
        previous = &row;
        NSString *name = [NSString stringWithUTF8String:r.name.c_str()];
        if (!name || !parent) continue;
        [results addObject:[[MEFileResult alloc] initWithName:name path:parent
                                                        type:r.type size:r.size modTime:r.modTime
                                                  databaseID:database databaseName:databaseName online:row.online]];
    }
    return results;
}

- (NSArray<MEFileResult *> *)queryResults:(NSString *)keyword maxResults:(uint32_t)maxResults {
    return [self queryResults:keyword maxResults:maxResults sessionId:0 databaseID:@""];
}

- (NSArray<MEFileResult *> *)queryResults:(NSString *)keyword maxResults:(uint32_t)maxResults sessionId:(uint64_t)sessionId {
    return [self queryResults:keyword maxResults:maxResults sessionId:sessionId databaseID:@""];
}

- (NSArray<MEFileResult *> *)queryResults:(NSString *)keyword maxResults:(uint32_t)maxResults
                               sessionId:(uint64_t)sessionId databaseID:(NSString *)databaseID {
    return bridgeDatabaseResults(queryIndexDatabases([self _databaseSources:databaseID], [keyword UTF8String], maxResults, sessionId));
}

- (void)cancelSession:(uint64_t)sessionId {
    cancelDatabaseQuery(sessionId);
    for (const auto& source : [self _databaseSources:@""]) if (source.engine) source.engine->cancelSession(sessionId);
}

- (NSArray<MEFileResult *> *)recentResults:(uint32_t)count {
    return [self recentResults:count databaseID:@""];
}

- (NSArray<MEFileResult *> *)recentResults:(uint32_t)count databaseID:(NSString *)databaseID {
    return bridgeDatabaseResults(queryIndexDatabases([self _databaseSources:databaseID], "", count, 0, true));
}

- (NSArray<MEHighlightHint *> *)parseHighlightHints:(NSString *)query {
    std::string q([query UTF8String]);
    auto hints = extractHighlightHints(q);

    NSMutableArray<MEHighlightHint *> *result = [NSMutableArray arrayWithCapacity:hints.size()];
    for (auto& h : hints) {
        NSString *text = [NSString stringWithUTF8String:h.text.c_str()];
        if (!text) continue;
        [result addObject:[[MEHighlightHint alloc] initWithText:text
                                                         field:static_cast<uint8_t>(h.field)
                                                     matchMode:static_cast<uint8_t>(h.mode)
                                                 caseSensitive:h.caseSensitive ? YES : NO]];
    }
    return result;
}

/// Walk AST to collect UI command nodes (sort:, columns:).
static void collectUICommands(const QueryNode& node,
                              NSMutableDictionary<NSString *, NSString *> *dict) {
    if (node.type == QueryNodeType::FILTER && node.isUICommand) {
        NSString *key = [NSString stringWithUTF8String:node.uiAction.c_str()];
        NSString *val = [NSString stringWithUTF8String:node.filterArg.c_str()];
        if (key && val) dict[key] = val;
        return;
    }
    for (auto& child : node.children) {
        collectUICommands(*child, dict);
    }
}

- (NSDictionary<NSString *, NSString *> *)extractUICommandsFromQuery:(NSString *)query {
    std::string q([query UTF8String]);
    if (q.empty()) return @{};

    auto ast = QueryParser::parse(q);
    if (!ast) return @{};

    NSMutableDictionary<NSString *, NSString *> *result = [NSMutableDictionary dictionary];
    collectUICommands(*ast, result);
    return result;
}

- (uint32_t)recordCount {
    uint64_t count = 0;
    for (const auto& source : [self _databaseSources:@""]) if (source.engine) count += source.engine->recordCount();
    return static_cast<uint32_t>(std::min<uint64_t>(count, UINT32_MAX));
}

- (uint32_t)liveRecordCount {
    uint64_t count = 0;
    for (const auto& source : [self _databaseSources:@""]) if (source.engine) count += source.engine->liveRecordCount();
    return static_cast<uint32_t>(std::min<uint64_t>(count, UINT32_MAX));
}

- (uint64_t)indexMemoryApproxBytes {
    uint64_t bytes = 0;
    for (const auto& source : [self _databaseSources:@""]) if (source.engine) bytes += source.engine->memoryBreakdown().totalApproxBytes;
    return bytes;
}

- (BOOL)saveIndexToFile:(NSString *)path {
    auto engine = _serviceEngine->safeEngine();
    if (!engine) return NO;
    IndexMetadata meta;
    meta.lastEventId = 0;
    meta.extra[IndexMetadata::kAppVersion] = "1.1.0";
    meta.extra[IndexMetadata::kOSVersion] = PathUtils::getOSVersionString();
    meta.extra[IndexMetadata::kRecordFormat] = "v3_inode";
    return engine->saveToFile(std::string([path UTF8String]), meta) ? YES : NO;
}

- (BOOL)loadIndexFromFile:(NSString *)path {
    auto engine = _serviceEngine->safeEngine();
    if (!engine) return NO;
    return engine->loadFromFile(std::string([path UTF8String])) ? YES : NO;
}

@end
