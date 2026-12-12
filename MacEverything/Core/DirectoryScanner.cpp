#include "CollectorMetrics.h"
#include "DirectoryScanner.h"
#include "Logger.h"
#include <sys/attr.h>
#include <sys/vnode.h>
#include <sys/types.h>
#include <unistd.h>
#include <fcntl.h>
#include <cstring>
#include <strings.h>
#include <cctype>
#include <cerrno>
#include <memory>
#include <sys/stat.h>
#include <fnmatch.h>
#include <algorithm>
#include <system_error>

static constexpr size_t ATTR_BUF_SIZE = 1 * 1024 * 1024; // 1 MB per-thread buffer

namespace {

bool pathContainsOrEquals(const std::string& parent, const std::string& child) {
    if (parent.empty()) return false;
    size_t parentLen = parent.size();
    while (parentLen > 1 && parent[parentLen - 1] == '/') {
        parentLen--;
    }
    if (parentLen == 1 && parent[0] == '/') return !child.empty() && child[0] == '/';
    if (child.size() == parentLen && child.compare(0, parentLen, parent, 0, parentLen) == 0) return true;
    return child.size() > parentLen &&
           child.compare(0, parentLen, parent, 0, parentLen) == 0 &&
           child[parentLen] == '/';
}

bool pathContainsComponentPath(const std::string& path, const std::string& componentPath) {
    if (componentPath.empty()) return false;
    size_t pos = path.find(componentPath);
    while (pos != std::string::npos) {
        const bool startsAtComponent = pos == 0 || path[pos - 1] == '/';
        const size_t end = pos + componentPath.size();
        const bool endsAtComponent = end == path.size() || path[end] == '/';
        if (startsAtComponent && endsAtComponent) {
            return true;
        }
        pos = path.find(componentPath, pos + 1);
    }
    return false;
}

bool isSystemFilteredPath(const std::string& path) {
    return path == "/System" ||
           path.rfind("/System/", 0) == 0 ||
           path == "/private/var" ||
           path.rfind("/private/var/", 0) == 0 ||
           pathContainsComponentPath(path, "Library/Caches") ||
           pathContainsComponentPath(path, ".Spotlight-V100") ||
           pathContainsComponentPath(path, ".fseventsd") ||
           pathContainsComponentPath(path, ".Trashes");
}

std::vector<std::string> systemAllowedPathsForRoots(const std::vector<std::string>& rootPaths) {
    std::vector<std::string> allowed;
    allowed.reserve(rootPaths.size());
    for (const auto& root : rootPaths) {
        if (!root.empty() && root != "/" && isSystemFilteredPath(root)) {
            allowed.push_back(root);
        }
    }
    return allowed;
}

std::string normalizedRootPath(const std::string& path) {
    size_t len = path.size();
    while (len > 1 && path[len - 1] == '/') {
        len--;
    }
    return path.substr(0, len);
}

std::vector<std::string> normalizedRootPaths(const std::vector<std::string>& rootPaths) {
    std::vector<std::string> normalized;
    normalized.reserve(rootPaths.size());
    for (const auto& rootPath : rootPaths) {
        if (!rootPath.empty()) {
            normalized.push_back(normalizedRootPath(rootPath));
        }
    }
    return normalized;
}

bool hasSystemAllowedPath(const ScanConfig& config, const std::string& path) {
    for (const auto& allowed : config.systemAllowedPaths) {
        if (pathContainsOrEquals(allowed, path)) {
            return true;
        }
    }
    return false;
}

} // namespace

void DirectoryScanner::scan(const std::string& rootPath) {
    scan(std::vector<std::string>{rootPath}, {});
}

void DirectoryScanner::scan(const std::vector<std::string>& rootPaths, const ScanConfig& config) {
    ME_COUNT(scan_starts, 1);
    // Reset state so scanner can be reused across multiple scans
    const auto roots = normalizedRootPaths(rootPaths);
    config_ = config;
    if (config_.systemAllowedPaths.empty()) {
        config_.systemAllowedPaths = systemAllowedPathsForRoots(roots);
    }
    preparePatterns();
    cancelled_.store(false, std::memory_order_relaxed);

    {
        std::lock_guard<std::mutex> lock(dedupMutex_);
        visitedDirs_.clear();
    }
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        activeTasks_ = 0;
        stopping_ = false;
        while (!workQueue_.empty()) workQueue_.pop();
    }
    threadResults_.clear();
    stats_.fileCount.store(0, std::memory_order_relaxed);
    stats_.dirCount.store(0, std::memory_order_relaxed);
    stats_.symlinkCount.store(0, std::memory_order_relaxed);
    stats_.otherCount.store(0, std::memory_order_relaxed);
    stats_.errorCount.store(0, std::memory_order_relaxed);

    rootIdentities_.clear();
    failedPaths_.clear();

    const unsigned hardware = std::clamp(std::thread::hardware_concurrency(), 4u, 32u);
    workerLimit_ = std::min(hardware, config_.maxThreads ? config_.maxThreads : 8u);
    LOG_INFO("Scanner", "Scanning from " << rootPaths.size() << " root(s)"
        << " (up to " << workerLimit_ << " threads)");

    // Slots must stay stable while newly dispatched workers start writing.
    threadResults_.resize(workerLimit_);
    workers_.reserve(workerLimit_ - 1);

    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        for (const auto& rootPath : roots) {
            struct stat rootStat;
            bool hardExcluded = false;
            for (const auto& excluded : config_.hardExcludedPaths) {
                if (pathContainsOrEquals(excluded, rootPath)) { hardExcluded = true; break; }
            }
            if (hardExcluded) continue;
            if (stat(rootPath.c_str(), &rootStat) != 0 || !S_ISDIR(rootStat.st_mode)) {
                recordFailure(rootPath);
                continue;
            }
            rootIdentities_.push_back({rootPath, {rootStat.st_dev, rootStat.st_ino}});
            if (!tryVisitDirectory(rootStat.st_dev, rootStat.st_ino)) continue;
            workQueue_.push(rootPath);
        }
        dispatchAvailableLocked();
    }

    workerThread(0);
    {
        std::lock_guard lock(queueMutex_);
        stopping_ = true; // no worker may add a thread while we join them
    }
    queueCV_.notify_all();
    for (auto& worker : workers_) worker.join();
    workers_.clear();
    // A mount can disappear or be replaced while enumeration is running.
    for (const auto& root : rootIdentities_) {
        struct stat current;
        if (stat(root.first.c_str(), &current) != 0 ||
            current.st_dev != root.second.dev || current.st_ino != root.second.ino) {
            recordFailure(root.first);
            // Unreadable children preserve old rows; a replaced root also
            // invalidates new rows observed under a different identity.
            for (auto& rows : threadResults_) {
                std::erase_if(rows, [&](const FileRecord& record) {
                    return pathContainsOrEquals(root.first, record.path) ||
                           (record.inode == root.second.ino && record.devId == root.second.dev &&
                            (record.path == "/" ? "/" : record.path + "/") + record.name == root.first);
                });
            }
        }
    }
}

std::vector<FileRecord> DirectoryScanner::takeResults() {
    if (!threadResults_.empty() &&
        std::all_of(threadResults_.begin() + 1, threadResults_.end(),
                    [](const auto& rows) { return rows.empty(); })) {
        auto rows = std::move(threadResults_.front());
        threadResults_.clear();
        return rows;
    }
    std::vector<FileRecord> merged;
    size_t total = 0;
    for (auto& v : threadResults_) total += v.size();
    merged.reserve(total);
    for (auto& v : threadResults_) {
        merged.insert(merged.end(),
                      std::make_move_iterator(v.begin()),
                      std::make_move_iterator(v.end()));
        v.clear();
        v.shrink_to_fit();
    }
    threadResults_.clear();
    return merged;
}

void DirectoryScanner::dispatchAvailableLocked() {
    if (stopping_ || isCancelled() || workQueue_.empty()) return;
    // A single root or a chain of one-child directories needs no new threads.
    if (workers_.empty() && workQueue_.size() == 1) return;
    const size_t idle = workers_.size() + 1 - activeTasks_;
    const size_t target = std::min(workerLimit_, workQueue_.size() + activeTasks_);
    for (size_t i = 0; i < std::min(idle, workQueue_.size()); ++i) queueCV_.notify_one();
    while (workers_.size() + 1 < target) {
        try {
            workers_.emplace_back(&DirectoryScanner::workerThread, this,
                                  static_cast<int>(workers_.size() + 1));
        } catch (const std::system_error&) {
            // The caller and existing workers can always drain the queue.
            workerLimit_ = workers_.size() + 1;
            break;
        }
    }
}

void DirectoryScanner::workerThread(int threadIndex) {
    // getattrlistbulk fills the bytes that we consume. Do not fault in and
    // zero a whole MiB for a directory containing only a few entries.
    std::unique_ptr<char[]> buffer;
    for (;;) {
        std::string dirPath;
        {
            std::unique_lock lock(queueMutex_);
            queueCV_.wait(lock, [this] {
                return stopping_ || isCancelled() || !workQueue_.empty() || !activeTasks_;
            });
            if (stopping_ || isCancelled() || workQueue_.empty()) return;
            dirPath = std::move(workQueue_.front());
            workQueue_.pop();
            ++activeTasks_;
        }

        if (!buffer) buffer.reset(new char[ATTR_BUF_SIZE]);
        scanDirectory(dirPath, buffer.get(), threadIndex);

        // Enqueue children before releasing the parent. Check for quiescence
        // under the same lock that protects waiters from missed wakeups.
        std::lock_guard lock(queueMutex_);
        if ((--activeTasks_ == 0 && workQueue_.empty()) || isCancelled())
            queueCV_.notify_all();
    }
}

void DirectoryScanner::scanDirectory(const std::string& dirPath, char* buffer, int threadIndex) {
    ME_COUNT(directory_opens, 1);
    if (isCancelled()) return;

    int dirfd = open(dirPath.c_str(), O_RDONLY | O_DIRECTORY);
    if (dirfd < 0) {
        recordFailure(dirPath);
        return;
    }
    struct stat opened;
    if (fstat(dirfd, &opened) != 0 || !isAllowedDevice(dirPath, opened.st_dev)) {
        recordFailure(dirPath);
        close(dirfd);
        return;
    }

    struct attrlist attrList;
    memset(&attrList, 0, sizeof(attrList));
    attrList.bitmapcount = ATTR_BIT_MAP_COUNT;
    attrList.commonattr = ATTR_CMN_RETURNED_ATTRS
                        | ATTR_CMN_NAME
                        | ATTR_CMN_ERROR
                        | ATTR_CMN_DEVID
                        | ATTR_CMN_OBJTYPE
                        | ATTR_CMN_CRTIME
                        | ATTR_CMN_ACCTIME
                        | ATTR_CMN_MODTIME
                        | ATTR_CMN_FILEID;
    attrList.fileattr = ATTR_FILE_DATALENGTH;

    // Keep only one batch of unsubmitted children per worker. An early
    // handoff lets siblings run while a wide parent is still being read.
    constexpr size_t batchSize = 64;
    std::vector<std::string> pendingDirs;
    auto submit = [&] {
        if (pendingDirs.empty()) return;
        std::lock_guard lock(queueMutex_);
        if (isCancelled() || stopping_) return;
        for (auto& dir : pendingDirs) workQueue_.push(std::move(dir));
        pendingDirs.clear();
        dispatchAvailableLocked();
    };
    std::string childPath = dirPath;
    if (childPath.back() != '/') childPath.push_back('/');
    const auto prefixLength = childPath.size();
    const bool systemParent = !config_.includeSystem && isSystemFilteredPath(dirPath);

    for (;;) {
        if (isCancelled()) break;

        int retcount = getattrlistbulk(dirfd, &attrList, buffer, ATTR_BUF_SIZE, FSOPT_NOFOLLOW);

        if (retcount == -1) {
            recordFailure(dirPath);
            break;
        }
        if (retcount == 0) {
            break;
        }

        uint64_t files = 0, dirs = 0, links = 0, others = 0;
        char* entry = buffer;
        for (int i = 0; i < retcount; i++) {
            if ((i % batchSize) == 0 && isCancelled()) break;
            char* field = entry;

            // 1. Entry length
            uint32_t entryLength;
            memcpy(&entryLength, field, sizeof(uint32_t));
            char* nextEntry = entry + entryLength;
            field += sizeof(uint32_t);

            // 2. Returned attributes
            attribute_set_t returned;
            memcpy(&returned, field, sizeof(attribute_set_t));
            field += sizeof(attribute_set_t);

            // 3. Error (special position after returned_attrs)
            uint32_t error = 0;
            if (returned.commonattr & ATTR_CMN_ERROR) {
                memcpy(&error, field, sizeof(uint32_t));
                field += sizeof(uint32_t);
            }

            // 4. Name reference (ATTR_CMN_NAME = 0x01)
            char* nameRefPtr = nullptr;
            attrreference_t nameRef = {};
            if (returned.commonattr & ATTR_CMN_NAME) {
                nameRefPtr = field;
                memcpy(&nameRef, field, sizeof(attrreference_t));
                field += sizeof(attrreference_t);
            }

            // 5. Device ID (ATTR_CMN_DEVID = 0x02)
            dev_t devid = 0;
            if (returned.commonattr & ATTR_CMN_DEVID) {
                memcpy(&devid, field, sizeof(dev_t));
                field += sizeof(dev_t);
            }

            // 6. Object type (ATTR_CMN_OBJTYPE = 0x08)
            fsobj_type_t objtype = VNON;
            if (returned.commonattr & ATTR_CMN_OBJTYPE) {
                memcpy(&objtype, field, sizeof(fsobj_type_t));
                field += sizeof(fsobj_type_t);
            }

            // 7. Creation time (ATTR_CMN_CRTIME = 0x200)
            struct timespec crtime = {};
            if (returned.commonattr & ATTR_CMN_CRTIME) {
                memcpy(&crtime, field, sizeof(struct timespec));
                field += sizeof(struct timespec);
            }

            // getattrlistbulk packs common attributes in increasing bit order.
            // 8. Modification time (ATTR_CMN_MODTIME = 0x400)
            struct timespec modtime = {};
            if (returned.commonattr & ATTR_CMN_MODTIME) {
                memcpy(&modtime, field, sizeof(struct timespec));
                field += sizeof(struct timespec);
            }

            // 9. Access time (ATTR_CMN_ACCTIME = 0x1000)
            struct timespec acctime = {};
            if (returned.commonattr & ATTR_CMN_ACCTIME) {
                memcpy(&acctime, field, sizeof(struct timespec));
                field += sizeof(struct timespec);
            }

            // 10. File ID (ATTR_CMN_FILEID = 0x02000000)
            uint64_t fileid = 0;
            if (returned.commonattr & ATTR_CMN_FILEID) {
                memcpy(&fileid, field, sizeof(uint64_t));
                field += sizeof(uint64_t);
            }

            // 11. Data length (ATTR_FILE_DATALENGTH = 0x200, file attr, only for VREG)
            off_t datalength = 0;
            if (returned.fileattr & ATTR_FILE_DATALENGTH) {
                memcpy(&datalength, field, sizeof(off_t));
                field += sizeof(off_t);
            }

            // Skip entries with errors
            if (error != 0) {
                // A failed entry may omit its name; retain this entire directory.
                recordFailure(dirPath);
                entry = nextEntry;
                continue;
            }

            // Extract name string
            if (!nameRefPtr) {
                entry = nextEntry;
                continue;
            }
            const char* name = nameRefPtr + nameRef.attr_dataoffset;
            if (name[0] == '\0') {
                entry = nextEntry;
                continue;
            }

            std::string_view filename(name);
            const bool directory = objtype == VDIR;
            // Never turn an inaccessible nested mount into an observed deletion.
            if (directory && config_.restrictToRootDevice) {
                childPath.resize(prefixLength);
                childPath.append(filename);
                if (!isAllowedDevice(childPath, devid)) {
                    recordFailure(childPath);
                    entry = nextEntry;
                    continue;
                }
            }
            if (excludedName(filename, directory)) {
                entry = nextEntry;
                continue;
            }
            // A new system-filtered component can only end in these names.
            const bool checkSystem = !config_.includeSystem &&
                (systemParent || filename == "Caches" || filename == "System" ||
                 filename == "var" || filename.front() == '.');
            if (directory || checkSystem || !config_.excludedPaths.empty() ||
                !config_.hardExcludedPaths.empty()) {
                if (!directory || !config_.restrictToRootDevice) {
                    childPath.resize(prefixLength);
                    childPath.append(filename);
                }
                if (excludedPath(childPath, checkSystem)) {
                    entry = nextEntry;
                    continue;
                }
            }

            uint8_t type;
            if (directory) {
                // An explicitly queued child root still has a directory
                // record in the parent, but must never be enumerated twice.
                const bool discovered = tryVisitDirectory(devid, fileid);
                if (!discovered && std::none_of(rootIdentities_.begin(), rootIdentities_.end(),
                    [&](const auto& root) {
                        return root.first == childPath && root.second == InodeKey{devid, fileid};
                    })) {
                    entry = nextEntry;
                    continue;
                }
                const bool bundle = filename.size() > 4 &&
                    strcasecmp(name + filename.size() - 4, ".app") == 0;
                if (discovered && (!bundle || config_.includeAppBundleContents)) {
                    pendingDirs.push_back(childPath);
                    if (pendingDirs.size() >= batchSize) submit();
                }
                type = bundle ? 5 : 2;
                ++dirs;
            } else if (objtype == VREG) {
                type = 1;
                ++files;
            } else if (objtype == VLNK) {
                type = 3;
                ++links;
            } else {
                type = 4;
                ++others;
            }
            threadResults_[threadIndex].push_back({std::string(filename), dirPath, type,
                type == 1 ? static_cast<uint64_t>(datalength) : 0,
                modtime.tv_sec, crtime.tv_sec, acctime.tv_sec, fileid, static_cast<int32_t>(devid)});
            entry = nextEntry;
        }
        if (files) stats_.fileCount.fetch_add(files, std::memory_order_relaxed);
        if (dirs) stats_.dirCount.fetch_add(dirs, std::memory_order_relaxed);
        if (links) stats_.symlinkCount.fetch_add(links, std::memory_order_relaxed);
        if (others) stats_.otherCount.fetch_add(others, std::memory_order_relaxed);
        submit();
    }
    close(dirfd);
}

bool DirectoryScanner::tryVisitDirectory(dev_t dev, uint64_t ino) {
    InodeKey key{dev, ino};
    std::lock_guard<std::mutex> lock(dedupMutex_);
    return visitedDirs_.insert(key).second;
}

void DirectoryScanner::preparePatterns() {
    asciiPatterns_.clear();
    remainingPatterns_.clear();
    for (const auto& pattern : config_.excludedPatterns) {
        if (pattern.empty()) continue;
        const bool suffix = pattern.front() == '*';
        auto literal = pattern.substr(suffix ? 1 : 0);
        if (literal.find_first_of("*?[\\") != std::string::npos ||
            !std::all_of(literal.begin(), literal.end(), [](unsigned char c) { return c < 128; })) {
            remainingPatterns_.push_back(pattern);
            continue;
        }
        for (char& c : literal) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        asciiPatterns_.push_back({std::move(literal), suffix});
    }
}

bool DirectoryScanner::excludedName(std::string_view name, bool isDirectory) const {
    if (!config_.includeHidden && name.front() == '.') return true;
    if (config_.excludedPatterns.empty()) return false;
    const bool ascii = !asciiPatterns_.empty() &&
        std::all_of(name.begin(), name.end(), [](unsigned char c) { return c < 128; });
    if (ascii) {
        for (const auto& pattern : asciiPatterns_) {
            const size_t len = pattern.text.size();
            if (pattern.suffix ? name.size() < len : name.size() != len) continue;
            const auto tail = name.substr(name.size() - len);
            if (std::equal(tail.begin(), tail.end(), pattern.text.begin(),
                           [](unsigned char c, char lower) { return std::tolower(c) == lower; }))
                return true;
        }
    }
    // name points to the NUL-terminated ATTR_CMN_NAME in this attribute batch.
    for (const auto& pattern : ascii ? remainingPatterns_ : config_.excludedPatterns) {
        if (pattern.empty()) continue;
        if (fnmatch(pattern.c_str(), name.data(), FNM_CASEFOLD) == 0 ||
            (isDirectory && pattern == name)) return true;
    }
    return false;
}

bool DirectoryScanner::excludedPath(const std::string& fullPath, bool checkSystem) const {
    for (const auto& excluded : config_.hardExcludedPaths) {
        if (pathContainsOrEquals(excluded, fullPath)) return true;
    }
    if (checkSystem && isSystemFilteredPath(fullPath) &&
        !hasSystemAllowedPath(config_, fullPath)) return true;
    for (const auto& excluded : config_.excludedPaths) {
        if (excluded.empty()) continue;
        if (fullPath == excluded) return true;
        if (fullPath.size() > excluded.size() &&
            fullPath.compare(0, excluded.size(), excluded) == 0 &&
            fullPath[excluded.size()] == '/') return true;
    }
    return false;
}

void DirectoryScanner::recordFailure(const std::string& path) {
    stats_.errorCount.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(failureMutex_);
    if (std::find(failedPaths_.begin(), failedPaths_.end(), path) == failedPaths_.end()) {
        failedPaths_.push_back(path);
    }
}

bool DirectoryScanner::isAllowedDevice(const std::string& path, dev_t device) const {
    if (!config_.restrictToRootDevice) return true;
    const std::pair<std::string, InodeKey>* closest = nullptr;
    for (const auto& root : rootIdentities_) {
        if (pathContainsOrEquals(root.first, path) &&
            (!closest || root.first.size() > closest->first.size())) closest = &root;
    }
    return closest && closest->second.dev == device;
}

bool DirectoryScanner::wasPathScannedSuccessfully(const std::string& path) const {
    if (isCancelled()) return false;
    bool insideRoot = false;
    for (const auto& root : rootIdentities_) {
        if (pathContainsOrEquals(root.first, path)) { insideRoot = true; break; }
    }
    if (!insideRoot) return false;
    for (const auto& failure : failedPaths_) {
        if (pathContainsOrEquals(failure, path)) return false;
    }
    return true;
}
