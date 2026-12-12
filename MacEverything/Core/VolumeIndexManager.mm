#include "IndexDurability.h"
#include "VolumeIndexManager.h"
#include "SubtreeRecords.h"
#include "Logger.h"
#import <Foundation/Foundation.h>
#include <CoreServices/CoreServices.h>
#include <CommonCrypto/CommonDigest.h>
#include <algorithm>
#include <cerrno>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <fnmatch.h>
#include <future>
#include <map>
#include <set>
#include <unordered_map>
#include <sys/mount.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

namespace {
std::string stringValue(NSString* value) { return [value isKindOfClass:[NSString class]] ? std::string(value.UTF8String ?: "") : ""; }
NSString* ns(const std::string& value) { return [NSString stringWithUTF8String:value.c_str()] ?: @""; }
std::string normalized(std::string path) {
    while (path.size() > 1 && path.back() == '/') path.pop_back();
    return path;
}
bool within(const std::string& parent, const std::string& path) {
    return parent == "/" || path == parent ||
        (path.size() > parent.size() && path.compare(0, parent.size(), parent) == 0 && path[parent.size()] == '/');
}
std::string encoded(const std::string& value) {
    static constexpr char hex[] = "0123456789abcdef";
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(value.data(), static_cast<CC_LONG>(value.size()), digest);
    std::string result;
    for (unsigned char c : digest) { result += hex[c >> 4]; result += hex[c & 15]; }
    return result;
}
std::map<std::string, std::string> mountedImagePaths() {
    // hdiutil reports the actual image-to-mount mapping, including synthesized
    // APFS volumes. Names and the removable flag cannot distinguish a DMG from
    // a real external disk. Discovery runs on the volume worker, not the UI.
    NSTask* task = [[NSTask alloc] init];
    task.executableURL = [NSURL fileURLWithPath:@"/usr/bin/hdiutil"];
    task.arguments = @[@"info", @"-plist"];
    NSPipe* output = [NSPipe pipe];
    task.standardOutput = output;
    task.standardError = [NSFileHandle fileHandleWithNullDevice];
    std::map<std::string, std::string> result;
    if (![task launchAndReturnError:nil]) return result;
    NSData* data = [output.fileHandleForReading readDataToEndOfFile];
    [task waitUntilExit];
    if (task.terminationStatus != 0) return result;
    id plist = [NSPropertyListSerialization propertyListWithData:data options:NSPropertyListImmutable format:nil error:nil];
    if (![plist isKindOfClass:[NSDictionary class]]) return result;
    id images = plist[@"images"];
    if (![images isKindOfClass:[NSArray class]]) return result;
    for (id image in images) {
        if (![image isKindOfClass:[NSDictionary class]]) continue;
        const auto imagePath = stringValue(image[@"image-path"]);
        id entities = image[@"system-entities"];
        if (imagePath.empty() || ![entities isKindOfClass:[NSArray class]]) continue;
        for (id entity in entities) {
            if (![entity isKindOfClass:[NSDictionary class]]) continue;
            const auto mountPath = normalized(stringValue(entity[@"mount-point"]));
            if (!mountPath.empty()) result[mountPath] = imagePath;
        }
    }
    return result;
}
std::vector<VolumeIndexInfo> mountedVolumes() {
    @autoreleasepool {
        NSArray* keys = @[NSURLVolumeUUIDStringKey, NSURLVolumeNameKey];
        NSArray<NSURL*>* urls = [[NSFileManager defaultManager] mountedVolumeURLsIncludingResourceValuesForKeys:keys options:0];
        const auto imagePaths = mountedImagePaths();
        std::vector<VolumeIndexInfo> result;
        for (NSURL* url in urls) {
            const auto path = normalized(stringValue(url.path));
            // The startup volume's aliases and macOS auxiliary volumes must stay
            // in the primary index; separately mounted disks appear in /Volumes.
            if (!within("/Volumes", path) || path == "/Volumes") continue;
            NSNumber* isRoot = nil;
            [url getResourceValue:&isRoot forKey:NSURLVolumeIsRootFileSystemKey error:nil];
            if (isRoot.boolValue) continue;
            NSString* uuid = nil;
            NSString* name = nil;
            [url getResourceValue:&uuid forKey:NSURLVolumeUUIDStringKey error:nil];
            [url getResourceValue:&name forKey:NSURLVolumeNameKey error:nil];
            // Name/path fallback would silently merge different physical disks.
            // Filesystems without UUIDs use their stable mount source instead.
            std::string id = stringValue(uuid);
            if (id.empty()) {
                struct statfs st {};
                if (statfs(path.c_str(), &st) != 0) continue;
                std::string source = st.f_mntfromname;
                if (source.empty() || source.rfind("/dev/", 0) == 0) continue;
                id = "source-" + source;
            }
            const auto image = imagePaths.find(path);
            result.push_back({id, name ? stringValue(name) : std::filesystem::path(path).filename().string(), path, true, false, 0,
                image == imagePaths.end() ? std::string{} : image->second});
        }
        return result;
    }
}
FileRecord fromStat(const std::string& path, const struct stat& st) {
    FileRecord record {};
    auto slash = path.rfind('/');
    record.path = path.substr(0, slash);
    record.name = path.substr(slash + 1);
    record.type = S_ISREG(st.st_mode) ? 1 : S_ISDIR(st.st_mode) ? 2 : S_ISLNK(st.st_mode) ? 3 : 4;
    if (record.type == 2 && record.name.size() > 4) {
        auto ending = record.name.substr(record.name.size() - 4);
        std::transform(ending.begin(), ending.end(), ending.begin(), [](unsigned char c) { return std::tolower(c); });
        if (ending == ".app") record.type = 5;
    }
    record.size = S_ISREG(st.st_mode) ? st.st_size : 0;
    record.modTime = st.st_mtime;
    record.birthTime = st.st_birthtime;
    record.accessTime = st.st_atime;
    record.inode = st.st_ino;
    record.devId = static_cast<int32_t>(st.st_dev);
    return record;
}
bool appBundle(const std::string& name) {
    if (name.size() <= 4) return false;
    const auto ending = name.substr(name.size() - 4);
    return ending[0] == '.' && tolower(static_cast<unsigned char>(ending[1])) == 'a' &&
        tolower(static_cast<unsigned char>(ending[2])) == 'p' && tolower(static_cast<unsigned char>(ending[3])) == 'p';
}
bool equivalent(const FileRecord& a, const FileRecord& b) {
    // st_dev is a mount-session identifier, and access time can change merely
    // through reading the disk. Neither should rewrite an unchanged index.
    return a.name == b.name && a.path == b.path && a.type == b.type && a.size == b.size &&
        a.modTime == b.modTime && a.birthTime == b.birthTime && a.inode == b.inode;
}
}

struct VolumeIndexManager::State : std::enable_shared_from_this<VolumeIndexManager::State> {
    struct Entry {
        VolumeIndexInfo info;
        std::shared_ptr<SearchEngine> engine;
        std::shared_ptr<IndexPersistence> persistence;
        std::string directory;
        std::string signature;
        std::string journalUUID;
        std::string eventPrefix;
        std::string previousMountPath;
        std::set<std::string> mountAliases;
        uint64_t cursor = 0;
        bool missingLog = false;
        bool initialized = false;
        bool replayFailed = false;
        std::set<std::string> pendingRepairs;
        uint64_t generation = 0;
        dev_t device = 0;
        FSEventStreamRef stream = nullptr;
        dispatch_queue_t eventQueue = nullptr;
        struct Context { std::weak_ptr<State> state; std::string id; uint64_t generation; };
        std::unique_ptr<Context> context;
    };
    struct Event { std::string path; FSEventStreamEventFlags flags; uint64_t id; };
    ServiceConfig config;
    std::string directory;
    VolumeProvider provider;
    std::map<std::string, std::shared_ptr<Entry>> entries;
    std::function<void()> changed;
    std::shared_ptr<SearchEngine> pendingLegacy;
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<std::function<void()>> tasks;
    std::vector<std::pair<VolumeIndexInfo, std::shared_ptr<SearchEngine>>> snapshot;
    std::shared_ptr<DirectoryScanner> activeScanner;
    std::atomic<bool> stopping {false};
    bool started = false;
    bool legacyMigrationComplete = false;
    InstanceLock instanceLock;
    bool storageReady = false;
    std::thread worker;

    State(const ServiceConfig& c, std::string d, VolumeProvider p)
        : config(c), directory(std::move(d)), provider(p ? std::move(p) : mountedVolumes) {}
    bool enqueue(std::function<void()> task) {
        std::lock_guard<std::mutex> lock(mutex);
        if (stopping) return false;
        tasks.push_back(std::move(task));
        wake.notify_one();
        return true;
    }
    void run() {
        for (;;) {
            std::function<void()> task;
            {
                std::unique_lock<std::mutex> lock(mutex);
                wake.wait(lock, [&] { return stopping || !tasks.empty(); });
                if (stopping) break;
                task = std::move(tasks.front()); tasks.pop_front();
            }
            @autoreleasepool { task(); }
        }
        for (auto& pair : entries) {
            stopStream(*pair.second);
            checkpoint(*pair.second, false);
            durableWAL(*pair.second);
        }
        saveCatalog();
        instanceLock.unlock();
    }
    void publish() {
        std::vector<std::pair<VolumeIndexInfo, std::shared_ptr<SearchEngine>>> values;
        for (auto& pair : entries) {
            auto& e = *pair.second;
            e.info.recordCount = e.engine->liveRecordCount();
            values.emplace_back(e.info, e.engine);
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            snapshot = std::move(values);
        }
        if (!stopping && changed) changed();
    }
    std::shared_ptr<Entry> createEntry(VolumeIndexInfo info) {
        auto e = std::make_shared<Entry>();
        e->info = std::move(info);
        e->info.online = false;
        e->directory = directory + "/" + encoded(e->info.id);
        std::error_code ec;
        std::filesystem::create_directories(e->directory, ec);
        SearchEngineOptions options;
        options.enablePinyinInitials = config.enablePinyinInitials;
        options.enablePathTrigramIndex = config.enablePathTrigramIndex;
        e->engine = std::make_shared<SearchEngine>(options);
        auto base = e->directory + "/index";
        e->persistence = std::make_shared<IndexPersistence>(e->engine, base + ".bin", base + ".wal", base + ".pages", base + ".ptable", base + ".v6");
        // Config changes never invalidate an offline archive. An online disk is
        // reconciled conservatively after loading the durable records.
        e->cursor = e->persistence->load();
        struct stat log {};
        e->missingLog = stat((base + ".wal").c_str(), &log) != 0 || log.st_size < 8;
        e->persistence->attachWAL();
        entries[e->info.id] = e;
        return e;
    }
    void loadCatalog() {
        std::error_code ec;
        std::filesystem::create_directories(directory, ec);
        storageReady = instanceLock.tryLock(directory + "/.lock");
        if (!storageReady) return;
        NSDictionary* catalog = [NSDictionary dictionaryWithContentsOfFile:ns(directory + "/catalog.plist")];
        legacyMigrationComplete = [catalog[@"legacyMigrationComplete"] boolValue];
        NSArray* volumes = [catalog[@"volumes"] isKindOfClass:[NSArray class]] ? catalog[@"volumes"] : @[];
        for (NSDictionary* row in volumes) {
            if (stopping) break;
            if (![row isKindOfClass:[NSDictionary class]] || ![row[@"id"] isKindOfClass:[NSString class]]) continue;
            const auto id = stringValue(row[@"id"]);
            if (id.empty()) continue;
            auto e = createEntry({id, stringValue(row[@"name"]), stringValue(row[@"mountPath"]), false});
            e->info.imagePath = stringValue(row[@"imagePath"]);
            e->signature = stringValue(row[@"signature"]);
            e->journalUUID = stringValue(row[@"journalUUID"]);
            e->previousMountPath = stringValue(row[@"previousMountPath"]);
            if ([row[@"mountAliases"] isKindOfClass:[NSArray class]]) {
                for (NSString* path in row[@"mountAliases"])
                    if ([path isKindOfClass:[NSString class]]) e->mountAliases.insert(stringValue(path));
            }
            e->initialized = [row[@"initialized"] boolValue];
            if ([row[@"pendingRepairs"] isKindOfClass:[NSArray class]]) {
                for (NSString* path in row[@"pendingRepairs"])
                    if ([path isKindOfClass:[NSString class]]) e->pendingRepairs.insert(stringValue(path));
            }
            // Catalog cursor advances only after fsync of all preceding WAL
            // changes, so it also covers idle history replay with an empty WAL.
            const uint64_t catalogCursor = [row[@"cursor"] unsignedLongLongValue];
            const bool lostUpdates = e->missingLog && catalogCursor > e->cursor;
            e->cursor = std::max(e->cursor, catalogCursor);
            if (lostUpdates || e->persistence->needsReconciliation() ||
                (row[@"recordCount"] && [row[@"recordCount"] unsignedIntValue] != e->engine->liveRecordCount())) {
                e->initialized = false; e->cursor = 0;
            }
            if (!e->previousMountPath.empty() && remap(*e, e->previousMountPath, e->info.mountPath) && durableWAL(*e))
                e->previousMountPath.clear();
            publish();
        }
        for (auto& pair : entries) {
            if (stopping) break;
            pair.second->engine->completePhase2();
        }
    }
    bool saveCatalog() {
        if (!storageReady) return false;
        NSMutableArray* rows = [NSMutableArray array];
        for (const auto& pair : entries) {
            const auto& e = *pair.second;
            NSMutableArray* repairs = [NSMutableArray array];
            NSMutableArray* aliases = [NSMutableArray array];
            for (const auto& path : e.mountAliases) [aliases addObject:ns(path)];
            for (const auto& path : e.pendingRepairs) [repairs addObject:ns(path)];
            [rows addObject:@{@"id":ns(e.info.id), @"name":ns(e.info.name), @"mountPath":ns(e.info.mountPath), @"imagePath":ns(e.info.imagePath),
                @"signature":ns(e.signature), @"journalUUID":ns(e.journalUUID), @"previousMountPath":ns(e.previousMountPath), @"mountAliases":aliases, @"cursor":@(e.cursor),
                @"initialized":@(e.initialized), @"recordCount":@(e.engine->liveRecordCount()), @"pendingRepairs":repairs}];
        }
        NSDictionary* catalog = @{@"version":@1, @"volumes":rows, @"legacyMigrationComplete":@(legacyMigrationComplete)};
        const auto path = directory + "/catalog.plist";
        if (![catalog writeToFile:ns(path) atomically:YES]) {
            LOG_WARN("Volumes", "Unable to save volume catalog in " << directory);
            return false;
        }
        int fd = open(path.c_str(), O_RDONLY);
        bool ok = fd >= 0 && fsync(fd) == 0;
        if (fd >= 0) close(fd);
        int dirfd = open(directory.c_str(), O_RDONLY);
        if (dirfd >= 0) { if (fsync(dirfd) != 0) ok = false; close(dirfd); }
        return ok;
    }
    bool durableWAL(Entry& e) {
        return IndexDurability::sync(*e.persistence);
    }
    bool checkpoint(Entry& e, bool force) {
        IndexMetadata metadata;
        metadata.lastEventId = e.cursor;
        metadata.extra["volume_uuid"] = e.info.id;
        metadata.extra["mount_path"] = e.info.mountPath;
        struct stat base {};
        const bool missingBase = stat((e.directory + "/index.v6").c_str(), &base) != 0;
        const bool ok = force || missingBase ? IndexDurability::commit(*e.persistence, metadata)
                                             : IndexDurability::flushIfLarge(*e.persistence, metadata);
        if (!ok) {
            e.replayFailed = true;
            e.initialized = false;
        }
        return ok;
    }
    std::string mappedPath(const Entry& e, const std::string& path) const {
        if (within(e.info.mountPath, path)) return path;
        for (const auto& alias : e.mountAliases)
            if (!alias.empty() && within(alias, path)) return e.info.mountPath + path.substr(alias.size());
        return path;
    }
    std::vector<std::string> roots(const Entry& e) const {
        std::vector<std::string> result;
        const auto configured = config.scanRoots.empty() ? std::vector<std::string>{config.scanRoot} : config.scanRoots;
        for (auto path : configured) {
            path = mappedPath(e, normalized(std::move(path)));
            if (within(e.info.mountPath, path)) result.push_back(std::move(path));
        }
        if (result.empty()) result.push_back(e.info.mountPath);
        return result;
    }
    bool excludedVolume(const VolumeIndexInfo& info) const {
        // Mounted disk images (DMG/ISO/sparse images) are short-lived media,
        // most commonly installer volumes. Keep the image file searchable in
        // the local index, but do not create a separate durable database for
        // the volume it mounts.
        if (!info.imagePath.empty()) return true;
        for (const auto& excluded : config.excludedPaths)
            if (!excluded.empty() && within(normalized(excluded), info.mountPath)) return true;
        return false;
    }
    std::string signature(const Entry& e) const {
        std::string s = std::to_string(config.includeHidden) + std::to_string(config.includeSystem) + std::to_string(config.includeAppBundleContents);
        for (const auto& root : roots(e)) s += "|r:" + root.substr(e.info.mountPath.size());
        for (const auto& path : config.excludedPaths) s += "|e:" + path;
        for (const auto& pattern : config.excludedPatterns) s += "|p:" + pattern;
        return s;
    }
    bool mounted(const Entry& e) const {
        if (stopping || !e.info.imagePath.empty()) return false;
        const auto list = provider();
        for (const auto& volume : list) {
            if (volume.id != e.info.id || normalized(volume.mountPath) != e.info.mountPath) continue;
            struct stat st {};
            return stat(e.info.mountPath.c_str(), &st) == 0 && S_ISDIR(st.st_mode) && (!e.device || e.device == st.st_dev);
        }
        return false;
    }
    bool allowed(const Entry& e, const std::string& path) const {
        bool inRoots = false;
        for (const auto& root : roots(e)) if (within(root, path)) inRoots = true;
        if (!inRoots || !within(e.info.mountPath, path)) return false;
        for (const auto& excluded : config.excludedPaths)
            if (!excluded.empty() && within(mappedPath(e, normalized(excluded)), path)) return false;
        auto relative = path.substr(e.info.mountPath.size());
        size_t begin = relative.empty() || relative[0] != '/' ? 0 : 1;
        for (;;) {
            size_t end = relative.find('/', begin);
            auto component = relative.substr(begin, end == std::string::npos ? end : end - begin);
            if (!component.empty()) {
                if (component == "." || component == "..") return false;
                if (!config.includeHidden && component.front() == '.') return false;
                if (!config.includeSystem && (component == ".Spotlight-V100" || component == ".fseventsd" || component == ".Trashes")) return false;
                if (!config.includeAppBundleContents && end != std::string::npos && appBundle(component)) return false;
                for (const auto& pattern : config.excludedPatterns)
                    if (fnmatch(pattern.c_str(), component.c_str(), FNM_CASEFOLD) == 0) return false;
            }
            if (end == std::string::npos) break;
            begin = end + 1;
        }
        if (!config.includeSystem && relative.find("/Library/Caches/") != std::string::npos) return false;
        return true;
    }
    void apply(Entry& e, std::vector<SearchEngine::MutationOp>& ops) {
        if (ops.empty()) return;
        e.engine->batchMutate(std::move(ops));
        ops.clear();
        if (!IndexDurability::needsRecovery(*e.persistence)) checkpoint(e, false);
    }
    void repairLater(Entry& e, const std::string& path) {
        if (!within(e.info.mountPath, path)) return;
        for (const auto& parent : e.pendingRepairs) if (within(parent, path)) return;
        for (auto it = e.pendingRepairs.begin(); it != e.pendingRepairs.end();) {
            if (within(path, *it)) it = e.pendingRepairs.erase(it); else ++it;
        }
        e.pendingRepairs.insert(path);
    }
    bool reconcile(Entry& e, const std::string& root) {
        if (!mounted(e) || !within(e.info.mountPath, root)) {
            e.replayFailed = true;
            repairLater(e, root);
            return false;
        }
        struct stat before {};
        if (lstat(root.c_str(), &before) != 0 || !S_ISDIR(before.st_mode) || before.st_dev != e.device) {
            repairLater(e, root); return false;
        }
        auto scanner = std::make_shared<DirectoryScanner>();
        {
            std::lock_guard<std::mutex> lock(mutex); activeScanner = scanner;
        }
        ScanConfig scan;
        for (const auto& path : config.excludedPaths) scan.excludedPaths.push_back(mappedPath(e, path));
        scan.hardExcludedPaths = scan.excludedPaths;
        scan.excludedPatterns = config.excludedPatterns;
        scan.includeHidden = config.includeHidden;
        scan.includeSystem = config.includeSystem;
        scan.includeAppBundleContents = config.includeAppBundleContents;
        scan.restrictToRootDevice = true;
        scan.maxThreads = 4;
        scanner->scan(std::vector<std::string>{root}, scan);
        auto records = scanner->takeResults();
        {
            std::lock_guard<std::mutex> lock(mutex); activeScanner.reset();
        }
        struct stat after {};
        if (scanner->isCancelled() || !mounted(e) || lstat(root.c_str(), &after) != 0 ||
            after.st_dev != before.st_dev || after.st_ino != before.st_ino) {
            e.replayFailed = true;
            repairLater(e, root);
            return false;
        }
        const bool complete = scanner->getStats().errorCount.load() == 0;
        for (auto it = e.pendingRepairs.begin(); it != e.pendingRepairs.end();) {
            if (within(root, *it)) it = e.pendingRepairs.erase(it); else ++it;
        }
        for (const auto& failed : scanner->failedPaths()) repairLater(e, failed);
        if (!e.initialized && e.engine->recordCount() == 0) {
            records.erase(std::remove_if(records.begin(), records.end(), [&](const FileRecord& record) {
                return !allowed(e, SearchEngine::makeFullPath(record.path, record.name));
            }), records.end());
            // A first scan builds all secondary indices once and writes one
            // snapshot. Logging millions of individual inserts would overflow
            // the WAL and repeatedly rewrite the growing base file.
            e.engine->loadRecords(std::move(records));
            return (IndexDurability::needsRecovery(*e.persistence) || checkpoint(e, true)) && complete;
        }
        std::unordered_map<std::string, size_t> fresh;
        fresh.reserve(records.size());
        for (size_t i = 0; i < records.size(); ++i) {
            auto path = SearchEngine::makeFullPath(records[i].path, records[i].name);
            if (allowed(e, path)) fresh.emplace(std::move(path), i);
        }
        // Preserve scan order for upserts. Retire missing spellings before
        // adding replacements so a case-only rename keeps the new winner.
        std::vector<bool> unchangedRows(records.size());
        std::vector<std::string> removals;
        bool stable = SubtreeRecords::visit(*e.engine, {root}, [&](uint32_t, const FileRecord& old) {
            if (stopping) return false;
            auto path = SearchEngine::makeFullPath(old.path, old.name);
            auto it = fresh.find(path);
            if (it != fresh.end()) {
                unchangedRows[it->second] = equivalent(old, records[it->second]);
            } else if (scanner->wasPathScannedSuccessfully(path)) {
                removals.push_back(std::move(path));
            }
            return true;
        });
        auto sameRoot = [&] {
            struct stat current {};
            return !stopping && lstat(root.c_str(), &current) == 0 &&
                current.st_dev == before.st_dev && current.st_ino == before.st_ino;
        };
        if (!stable || !sameRoot() || !mounted(e)) {
            repairLater(e, root);
            return false;
        }
        std::vector<SearchEngine::MutationOp> ops;
        auto submit = [&] {
            if (!sameRoot()) { repairLater(e, root); return false; }
            apply(e, ops);
            return true;
        };
        for (auto& path : removals) {
            ops.push_back({SearchEngine::MutationOp::REMOVE, std::move(path), {}});
            if (ops.size() >= 2048 && !submit()) return false;
        }
        for (size_t i = 0; i < records.size(); ++i) {
            if (unchangedRows[i]) continue;
            auto path = SearchEngine::makeFullPath(records[i].path, records[i].name);
            const auto it = fresh.find(path);
            if (it == fresh.end() || it->second != i) continue;
            ops.push_back({SearchEngine::MutationOp::UPDATE, std::move(path), std::move(records[i])});
            if (ops.size() >= 2048 && !submit()) return false;
        }
        if (!submit()) return false;
        return complete;
    }
    bool remap(Entry& e, const std::string& oldRoot, const std::string& newRoot) {
        if (oldRoot == newRoot || oldRoot.empty()) return true;
        e.mountAliases.insert(oldRoot);
        std::set<std::string> remappedRepairs;
        for (const auto& path : e.pendingRepairs)
            remappedRepairs.insert(within(oldRoot, path) ? newRoot + path.substr(oldRoot.size()) : path);
        e.pendingRepairs = std::move(remappedRepairs);
        auto records = e.engine->exportRecords();
        std::vector<SearchEngine::MutationOp> ops;
        for (auto& record : records) {
            if (stopping) return false;
            const auto oldPath = SearchEngine::makeFullPath(record.path, record.name);
            if (!within(oldRoot, oldPath)) continue;
            const auto newPath = newRoot + oldPath.substr(oldRoot.size());
            auto slash = newPath.rfind('/');
            record.path = newPath.substr(0, slash);
            record.name = newPath.substr(slash + 1);
            ops.push_back({SearchEngine::MutationOp::REMOVE, oldPath, {}});
            ops.push_back({SearchEngine::MutationOp::UPDATE, newPath, std::move(record)});
            if (ops.size() >= 2048) apply(e, ops);
        }
        apply(e, ops);
        return true;
    }
    void stopStream(Entry& e) {
        ++e.generation;
        if (e.stream) {
            FSEventStreamStop(e.stream);
            FSEventStreamInvalidate(e.stream);
            FSEventStreamRelease(e.stream);
            e.stream = nullptr;
        }
        if (e.eventQueue) {
            dispatch_sync(e.eventQueue, ^{});
#if !__has_feature(objc_arc)
            dispatch_release(e.eventQueue);
#endif
            e.eventQueue = nullptr;
        }
        e.context.reset();
    }
    static void streamCallback(ConstFSEventStreamRef, void* context, size_t count, void* paths,
                               const FSEventStreamEventFlags flags[], const FSEventStreamEventId ids[]) {
        auto* ctx = static_cast<Entry::Context*>(context);
        auto state = ctx->state.lock();
        if (!state || state->stopping) return;
        const auto generation = ctx->generation;
        const auto id = ctx->id;
        std::vector<Event> batch;
        CFArrayRef values = static_cast<CFArrayRef>(paths);
        for (size_t i = 0; i < count; ++i) {
            NSString* value = (__bridge NSString*)CFArrayGetValueAtIndex(values, i);
            batch.push_back({stringValue(value), flags[i], ids[i]});
        }
        state->enqueue([state, id, generation, batch = std::move(batch)] { state->events(id, generation, batch); });
    }
    bool startStream(Entry& e, uint64_t since) {
        e.context = std::make_unique<Entry::Context>(Entry::Context{weak_from_this(), e.info.id, e.generation});
        FSEventStreamContext context {};
        context.info = e.context.get();
        CFStringRef root = CFStringCreateWithCString(kCFAllocatorDefault, e.eventPrefix.c_str(), kCFStringEncodingUTF8);
        CFArrayRef paths = CFArrayCreate(kCFAllocatorDefault, reinterpret_cast<const void**>(&root), 1, &kCFTypeArrayCallBacks);
        e.stream = FSEventStreamCreateRelativeToDevice(kCFAllocatorDefault, streamCallback, &context, e.device, paths,
            since ? since : kFSEventStreamEventIdSinceNow, 0.35,
            kFSEventStreamCreateFlagFileEvents | kFSEventStreamCreateFlagUseCFTypes | kFSEventStreamCreateFlagWatchRoot);
        CFRelease(paths);
        CFRelease(root);
        if (!e.stream) { e.context.reset(); return false; }
        e.eventQueue = dispatch_queue_create("com.maceverything.volume-events", DISPATCH_QUEUE_SERIAL);
        FSEventStreamSetDispatchQueue(e.stream, e.eventQueue);
        if (!FSEventStreamStart(e.stream)) { stopStream(e); return false; }
        return true;
    }
    std::string absoluteEventPath(const Entry& e, std::string path) {
        // Device-relative streams return paths relative to that device, even if
        // the disk reappears under a different mount point.
        while (!path.empty() && path.front() == '/') path.erase(path.begin());
        if (path.empty()) return e.info.mountPath;
        if (!e.eventPrefix.empty()) {
            if (!within(e.eventPrefix, path)) return {};
            path.erase(0, e.eventPrefix.size());
            while (!path.empty() && path.front() == '/') path.erase(path.begin());
        }
        if (path.empty()) return e.info.mountPath;
        for (const auto& component : std::filesystem::path(path))
            if (component == ".." || component == ".") return {};
        return e.info.mountPath + "/" + path;
    }
    void events(const std::string& id, uint64_t generation, const std::vector<Event>& batch) {
        auto it = entries.find(id);
        if (it == entries.end()) return;
        auto& e = *it->second;
        if (generation != e.generation || !e.info.online || !mounted(e)) return;
        // A final unmount flag invalidates earlier ENOENT observations in
        // the same batch. Retain the old cursor and recover on reconnect.
        if (std::any_of(batch.begin(), batch.end(), [](const Event& event) {
            return event.flags & kFSEventStreamEventFlagUnmount;
        })) {
            e.replayFailed = true;
            for (const auto& root : roots(e)) repairLater(e, root);
            saveCatalog();
            return;
        }
        bool ok = !e.replayFailed;
        uint64_t cursor = e.cursor;
        bool historyDone = false;
        std::set<std::string> rescans;
        std::vector<SearchEngine::MutationOp> ops;
        auto removeTree = [&](const std::string& path) {
            if (!mounted(e) || !IndexDurability::removeDirectory(*e.persistence, normalized(path))) {
                repairLater(e, std::filesystem::path(path).parent_path().string());
                e.replayFailed = true;
                ok = false;
            }
        };
        for (const auto& event : batch) {
            if (event.flags & kFSEventStreamEventFlagEventIdsWrapped) {
                cursor = 0;
                for (const auto& root : roots(e)) rescans.insert(root);
            }
            cursor = std::max(cursor, event.id);
            if (event.flags & kFSEventStreamEventFlagHistoryDone) { historyDone = true; continue; }
            auto path = absoluteEventPath(e, event.path);
            if (path.empty()) continue;
            if (event.flags & (kFSEventStreamEventFlagMustScanSubDirs | kFSEventStreamEventFlagUserDropped |
                              kFSEventStreamEventFlagKernelDropped | kFSEventStreamEventFlagEventIdsWrapped |
                              kFSEventStreamEventFlagRootChanged)) {
                if (event.flags & (kFSEventStreamEventFlagUserDropped | kFSEventStreamEventFlagKernelDropped | kFSEventStreamEventFlagEventIdsWrapped)) {
                    for (const auto& root : roots(e)) rescans.insert(root);
                } else {
                    for (const auto& root : roots(e)) {
                        if (within(path, root)) rescans.insert(root);
                        else if (within(root, path) && allowed(e, path)) {
                            if (!config.includeAppBundleContents && appBundle(path))
                                rescans.insert(std::filesystem::path(path).parent_path().string());
                            else
                                rescans.insert(path);
                        }
                    }
                }
                continue;
            }
            if (!allowed(e, path) || path == e.info.mountPath) continue;
            const auto old = SubtreeRecords::lookup(*e.engine, path).second;
            const bool wasDirectory = old.type == 2 || old.type == 5;
            struct stat st {};
            if (lstat(path.c_str(), &st) == 0) {
                if (st.st_dev != e.device) continue;
                auto record = fromStat(path, st);
                if (wasDirectory && !S_ISDIR(st.st_mode))
                    removeTree(SearchEngine::makeFullPath(old.path, old.name));
                if (!old.type || !equivalent(old, record))
                    ops.push_back({SearchEngine::MutationOp::UPDATE, path, std::move(record)});
                if (S_ISDIR(st.st_mode) && (event.flags & (kFSEventStreamEventFlagItemCreated | kFSEventStreamEventFlagItemRenamed)) &&
                    (config.includeAppBundleContents || !appBundle(path))) rescans.insert(path);
            } else if (errno == ENOENT || errno == ENOTDIR) {
                if (mounted(e)) {
                    // Removing a directory also removes its cached descendants.
                    // Treat flags as hints: a coalesced remove+create must keep
                    // the file currently present on disk.
                    if (wasDirectory || (event.flags & kFSEventStreamEventFlagItemIsDir))
                        removeTree(path);
                    else if (old.type && SearchEngine::makeFullPath(old.path, old.name) == path)
                        ops.push_back({SearchEngine::MutationOp::REMOVE, path, {}});
                } else {
                    repairLater(e, std::filesystem::path(path).parent_path().string());
                    e.replayFailed = true;
                    ok = false;
                }
            } else {
                repairLater(e, std::filesystem::path(path).parent_path().string());
                ok = false;
            }
            if (ops.size() >= 2048) apply(e, ops);
        }
        if (!mounted(e)) return;
        apply(e, ops);
        auto minimal = minimizeRescanPaths({rescans.begin(), rescans.end()});
        if (!minimal.empty()) { e.info.syncing = true; publish(); }
        for (const auto& path : minimal) if (!reconcile(e, path)) ok = false;
        const auto previousCursor = e.cursor;
        if (!e.replayFailed && (ok || !e.pendingRepairs.empty()) && mounted(e) && durableWAL(e))
            e.cursor = cursor;
        else e.replayFailed = true; // Never checkpoint beyond unrecorded work.
        if (historyDone || !minimal.empty()) e.info.syncing = false;
        if (historyDone && !config.realtimeMonitoring) stopStream(e);
        if (!checkpoint(e, false) || !saveCatalog()) {
            e.cursor = previousCursor;
            e.replayFailed = true;
        }
        publish();
    }
    void refresh() {
        if (!storageReady || stopping) return;
        auto volumes = provider();
        std::set<std::string> online;
        for (auto& info : volumes) {
            info.mountPath = normalized(std::move(info.mountPath));
            auto it = entries.find(info.id);
            // Preserve a previously identified image-backed database as an
            // offline archive when hdiutil discovery is transiently unavailable.
            // It remains visible so the user can remove it from Manage Databases,
            // but it is never scanned or updated again.
            const bool knownDiskImage = it != entries.end() && !it->second->info.imagePath.empty();
            if (info.id.empty() || info.mountPath.empty() || excludedVolume(info) || knownDiskImage) {
                if (!info.imagePath.empty() || knownDiskImage) {
                    LOG_INFO("Volumes", "Ignoring mounted disk image at " << info.mountPath);
                }
                continue;
            }
            auto e = it == entries.end() ? createEntry(info) : it->second;
            struct stat st {};
            if (stat(info.mountPath.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) continue;
            online.insert(info.id);
            bool mountChanged = e->info.mountPath != info.mountPath;
            bool reconnect = !e->info.online || e->device != st.st_dev || mountChanged;
            if (reconnect) stopStream(*e);
            auto oldPath = e->info.mountPath;
            e->info.name = info.name;
            // A transient discovery failure must not erase known offline provenance.
            if (!info.imagePath.empty()) e->info.imagePath = info.imagePath;
            e->info.mountPath = info.mountPath;
            e->info.online = true;
            e->device = st.st_dev;
            struct statfs fs {};
            e->eventPrefix.clear();
            if (statfs(info.mountPath.c_str(), &fs) == 0) {
                std::string deviceMount = normalized(fs.f_mntonname);
                e->eventPrefix = within(deviceMount, info.mountPath)
                    ? info.mountPath.substr(deviceMount == "/" ? 1 : deviceMount.size())
                    : info.mountPath.substr(1);
                while (!e->eventPrefix.empty() && e->eventPrefix.front() == '/') e->eventPrefix.erase(e->eventPrefix.begin());
            }
            if (mountChanged) {
                e->previousMountPath = oldPath;
                // Persist the rename intent first. A crash halfway through a
                // large path remap is resumed after replaying its WAL.
                if (!saveCatalog()) { e->info.mountPath = oldPath; continue; }
                if (remap(*e, oldPath, info.mountPath) && durableWAL(*e)) e->previousMountPath.clear();
            }
            if (!reconnect) continue;
            e->replayFailed = false;
            e->info.syncing = true;
            publish();
            auto wantedSignature = signature(*e);
            // Zero means no usable journal (common on network filesystems).
            const auto current = FSEventsGetLastEventIdForDeviceBeforeTime(e->device, CFAbsoluteTimeGetCurrent());
            std::string journalUUID;
            CFUUIDRef journal = FSEventsCopyUUIDForDevice(e->device);
            if (journal) {
                CFStringRef text = CFUUIDCreateString(kCFAllocatorDefault, journal);
                journalUUID = stringValue((__bridge NSString*)text);
                CFRelease(text); CFRelease(journal);
            }
            bool full = !e->initialized || e->signature != wantedSignature || !e->cursor || !current || e->cursor > current ||
                journalUUID.empty() || journalUUID != e->journalUUID;
            uint64_t baseline = full ? current : e->cursor;
            bool watching = startStream(*e, baseline);
            if (full || !watching) {
                bool complete = true;
                for (const auto& root : roots(*e)) if (!reconcile(*e, root)) complete = false;
                if (!e->replayFailed && mounted(*e) && (complete || !e->pendingRepairs.empty())) {
                    if (complete && e->signature != wantedSignature) {
                        std::vector<std::string> excludedRecords;
                        const auto total = e->engine->recordCount();
                        for (uint32_t start = 0; start < total; start += 4096) {
                            e->engine->forEachRecordInRange(start, 4096, [&](uint32_t, const FileRecord& record, const std::string&) {
                                if (!record.type) return;
                                auto path = SearchEngine::makeFullPath(record.path, record.name);
                                if (!allowed(*e, path)) excludedRecords.push_back(std::move(path));
                            });
                        }
                        std::vector<SearchEngine::MutationOp> ops;
                        for (auto& path : excludedRecords) {
                            ops.push_back({SearchEngine::MutationOp::REMOVE, std::move(path), {}});
                            if (ops.size() >= 2048) apply(*e, ops);
                        }
                        apply(*e, ops);
                    }
                    bool ready = !e->replayFailed;
                    if (IndexDurability::needsRecovery(*e->persistence)) {
                        IndexMetadata metadata;
                        metadata.extra["volume_uuid"] = e->info.id;
                        metadata.extra["mount_path"] = e->info.mountPath;
                        ready = ready && complete && IndexDurability::recoverAfterReconciliation(
                            *e->persistence, metadata, [&] { return mounted(*e); });
                    }
                    if (ready && durableWAL(*e) && mounted(*e)) {
                        e->initialized = true;
                        e->signature = wantedSignature;
                        e->journalUUID = journalUUID;
                        e->cursor = baseline;
                    } else { e->initialized = false; e->replayFailed = true; }
                } else {
                    e->replayFailed = true;
                    e->initialized = false;
                }
                e->info.syncing = false;
                if (!config.realtimeMonitoring && !baseline) stopStream(*e);
            } else if (!e->pendingRepairs.empty()) {
                const auto pending = e->pendingRepairs;
                for (const auto& path : pending) reconcile(*e, path);
            }
            // Even with monitoring disabled, replay missed changes before
            // stopping the stream at HistoryDone.
            if (!checkpoint(*e, false) || !durableWAL(*e) || !saveCatalog()) {
                e->initialized = false;
                e->replayFailed = true;
                e->cursor = 0;
            }
            publish();
        }
        for (auto& pair : entries) {
            auto& e = *pair.second;
            if (e.info.online && !online.count(e.info.id)) {
                stopStream(e);
                e.info.online = false;
                e.info.syncing = false;
                checkpoint(e, false);
                durableWAL(e);
            }
        }
        saveCatalog();
        publish();
    }
    void migrate(std::shared_ptr<SearchEngine> legacy) {
        if (!storageReady || !legacy || legacyMigrationComplete) return;
        uint32_t count = legacy->recordCount();
        std::set<std::string> imported;
        for (uint32_t start = 0; start < count && !stopping; start += 4096) {
            std::map<std::string, std::vector<FileRecord>> groups;
            legacy->forEachRecordInRange(start, 4096, [&](uint32_t, const FileRecord& record, const std::string&) {
                if (!record.type) return;
                const auto path = SearchEngine::makeFullPath(record.path, record.name);
                if (!within("/Volumes", path) || path == "/Volumes") return;
                auto slash = path.find('/', 9);
                auto root = path.substr(0, slash);
                groups[root].push_back(record);
            });
            for (auto& group : groups) {
                VolumeIndexInfo info {"legacy-" + group.first, std::filesystem::path(group.first).filename().string(), group.first, false};
                // Legacy records contain no filesystem UUID. A currently
                // mounted disk at this path might be a completely different
                // device, so preserve the old data as a separate archive.
                auto it = entries.find(info.id);
                auto e = it == entries.end() ? createEntry(info) : it->second;
                std::vector<SearchEngine::MutationOp> ops;
                for (auto& record : group.second) {
                    auto path = SearchEngine::makeFullPath(record.path, record.name);
                    if (e->engine->indexForPath(path) == UINT32_MAX) ops.push_back({SearchEngine::MutationOp::UPDATE, path, std::move(record)});
                }
                apply(*e, ops);
                imported.insert(info.id);
            }
        }
        bool durable = !stopping;
        for (const auto& id : imported) {
            auto& e = *entries.at(id);
            checkpoint(e, true);
            // Migration happens once. Verify the recoverable base + WAL before
            // recording completion, so retrying after a disk-write failure is safe.
            auto recovered = std::make_shared<SearchEngine>(SearchEngineOptions::compressedMemoryMode());
            FlatIndexWriter reader(e.directory + "/index.v6");
            IndexMetadata metadata;
            const bool baseLoaded = reader.load(*recovered, &metadata);
            recovered->replayWALEntries(IndexWAL::readAll(e.persistence->activeWALPath()));
            if ((!baseLoaded && recovered->liveRecordCount() == 0 && e.engine->liveRecordCount() != 0) ||
                recovered->liveRecordCount() != e.engine->liveRecordCount() || !durableWAL(e)) durable = false;
        }
        if (durable) legacyMigrationComplete = true;
        if (!saveCatalog()) legacyMigrationComplete = false;
        publish();
    }
};

VolumeIndexManager::VolumeIndexManager(const ServiceConfig& config, const std::string& storageDirectory, VolumeProvider provider)
    : state_(std::make_shared<State>(config, storageDirectory, std::move(provider))) {}
VolumeIndexManager::~VolumeIndexManager() { shutdown(); }
void VolumeIndexManager::start() {
    auto state = state_;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->started || state->stopping) return;
        state->started = true;
        state->changed = onIndexChanged;
    }
    state->enqueue([state] {
        state->loadCatalog();
        state->migrate(std::move(state->pendingLegacy));
        state->refresh();
    });
    state->worker = std::thread([state] { state->run(); });
}
void VolumeIndexManager::refreshVolumes() {
    auto state = state_;
    state->enqueue([state] { state->refresh(); });
}
void VolumeIndexManager::updateConfig(const ServiceConfig& config) {
    auto state = state_;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (!state->started) { state->config = config; return; }
    }
    state->enqueue([state, config] {
        state->config = config;
        for (auto& pair : state->entries) {
            state->stopStream(*pair.second);
            pair.second->info.online = false;
        }
        state->refresh();
    });
}
void VolumeIndexManager::rebuildOnlineVolumes() {
    auto state = state_;
    state->enqueue([state] {
        for (auto& pair : state->entries) {
            auto& entry = *pair.second;
            if (!entry.info.online) continue;
            state->stopStream(entry);
            entry.initialized = false;
            entry.info.online = false;
        }
        state->refresh();
    });
}
void VolumeIndexManager::removeDatabase(const std::string& id, RemoveCallback completion) {
    auto state = state_;
    auto callback = std::move(completion);
    if (!state->enqueue([state, id, callback] {
        auto finish = [&](bool success) { if (callback) callback(success); };
        auto found = state->entries.find(id);
        if (!state->storageReady || found == state->entries.end() ||
            found->second->info.online || found->second->info.syncing) {
            finish(false);
            return;
        }

        auto entry = found->second;
        const std::filesystem::path storage = std::filesystem::path(state->directory).lexically_normal();
        const std::filesystem::path target = std::filesystem::path(entry->directory).lexically_normal();
        if (target.parent_path() != storage || target.filename().empty() ||
            target.filename() != encoded(id)) {
            LOG_ERROR("Volumes", "Refusing to remove index outside volume storage: " << target.string());
            finish(false);
            return;
        }

        // Make deletion durable in the catalog first. If the process exits
        // during file cleanup, orphaned cache bytes stay invisible and harmless.
        state->entries.erase(found);
        if (!state->saveCatalog()) {
            state->entries[id] = entry;
            state->publish();
            finish(false);
            return;
        }
        state->publish();
        entry->persistence.reset(); // detach and close WAL before removing files

        std::error_code error;
        std::filesystem::remove_all(target, error);
        if (error) {
            LOG_ERROR("Volumes", "Unable to remove database " << id << ": " << error.message());
            // The durable catalog entry is already gone; report logical
            // deletion as successful even if orphaned cache bytes need later
            // filesystem cleanup.
            finish(true);
            return;
        }
        LOG_INFO("Volumes", "Removed disconnected database " << id);
        finish(true);
    }) && callback) {
        callback(false);
    }
}
void VolumeIndexManager::migrateLegacyRecords(std::shared_ptr<SearchEngine> legacy) {
    auto state = state_;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (!state->started) { state->pendingLegacy = std::move(legacy); return; }
    }
    state->enqueue([state, legacy = std::move(legacy)] { state->migrate(legacy); });
}
void VolumeIndexManager::shutdown() {
    auto state = state_;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->stopping = true;
        if (state->activeScanner) state->activeScanner->cancel();
        state->wake.notify_all();
    }
    if (state->worker.joinable()) state->worker.join();
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->tasks.clear();
        state->changed = {};
    }
}
void VolumeIndexManager::waitForIdle() {
    auto state = state_;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (!state->started || state->stopping) return;
    }
    auto done = std::make_shared<std::promise<void>>();
    auto future = done->get_future();
    if (state->enqueue([done] { done->set_value(); })) future.wait();
}
std::vector<VolumeIndexInfo> VolumeIndexManager::databases() {
    std::lock_guard<std::mutex> lock(state_->mutex);
    std::vector<VolumeIndexInfo> result;
    for (const auto& item : state_->snapshot) result.push_back(item.first);
    return result;
}
std::vector<std::pair<VolumeIndexInfo, std::shared_ptr<SearchEngine>>> VolumeIndexManager::searchableEngines(const std::string& id) {
    std::lock_guard<std::mutex> lock(state_->mutex);
    std::vector<std::pair<VolumeIndexInfo, std::shared_ptr<SearchEngine>>> result;
    for (const auto& item : state_->snapshot) if (id.empty() || id == item.first.id) result.push_back(item);
    return result;
}
