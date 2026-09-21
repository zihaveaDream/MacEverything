#import "MacSearchBridge_Internal.h"
#import "MacSearchBridge+Content.h"
#include "Logger.h"
#include "ContentSearch.h"

@implementation MacSearchBridge (Content)

- (NSArray<MEContentResult *> *)queryContent:(NSString *)keyword maxResults:(uint32_t)maxResults {
    return [self queryContent:keyword maxResults:maxResults roots:@[] excludedPaths:@[] sessionId:0];
}

- (NSArray<MEContentResult *> *)queryContent:(NSString *)keyword
                                maxResults:(uint32_t)maxResults
                                     roots:(NSArray<NSString *> *)roots
                             excludedPaths:(NSArray<NSString *> *)excludedPaths
                                 sessionId:(uint64_t)sessionId {
    auto engine = _serviceEngine->safeEngine();
    auto contentIndex = _serviceEngine->safeContentIndex();
    if (!engine || !contentIndex || !keyword.UTF8String) return @[];
    auto paths = [](NSArray<NSString *> *values) {
        std::vector<std::string> result;
        for (NSString *value in values) {
            const char* path = value.UTF8String;
            if (path && path[0] == '/') result.emplace_back(path);
        }
        return result;
    };
    auto matches = searchFileContents(*engine, *contentIndex, keyword.UTF8String,
        maxResults, paths(roots), paths(excludedPaths), sessionId);
    NSMutableArray<MEContentResult *> *results = [NSMutableArray arrayWithCapacity:matches.size()];
    for (const auto& match : matches) {
        NSString *name = [NSString stringWithUTF8String:match.fileName.c_str()];
        NSString *path = [NSString stringWithUTF8String:match.filePath.c_str()];
        NSString *snippet = [NSString stringWithUTF8String:match.snippet.c_str()];
        if (!name || !path || !snippet) continue;
        [results addObject:[[MEContentResult alloc] initWithFileName:name filePath:path
            snippet:snippet matchOffset:match.matchOffset fileType:match.fileType]];
    }
    return results;
}

- (void)setContentExtensions:(NSArray<NSString *> *)extensions {
    auto contentIndex = _serviceEngine->safeContentIndex();
    if (!contentIndex) return;
    std::vector<std::string> exts;
    exts.reserve(extensions.count);
    for (NSString *ext in extensions) {
        exts.push_back(std::string([ext UTF8String]));
    }
    contentIndex->setExtensions(exts);
}

- (void)setContentMaxFileSize:(uint64_t)bytes {
    auto contentIndex = _serviceEngine->safeContentIndex();
    if (contentIndex) {
        contentIndex->setMaxFileSize(bytes);
    }
}

- (uint32_t)contentIndexedFileCount {
    auto contentIndex = _serviceEngine->safeContentIndex();
    return contentIndex ? contentIndex->indexedFileCount() : 0;
}

- (NSArray<NSString *> *)contentGetExtensions {
    auto contentIndex = _serviceEngine->safeContentIndex();
    if (!contentIndex) return @[];
    auto exts = contentIndex->getExtensions();
    NSMutableArray<NSString *> *result = [NSMutableArray arrayWithCapacity:exts.size()];
    for (const auto& ext : exts) {
        NSString *str = [NSString stringWithUTF8String:ext.c_str()];
        if (!str) continue;
        [result addObject:str];
    }
    return result;
}

- (uint64_t)contentGetMaxFileSize {
    auto contentIndex = _serviceEngine->safeContentIndex();
    return contentIndex ? contentIndex->getMaxFileSize() : (1 * 1024 * 1024);
}

- (void)rebuildContentIndex {
    _serviceEngine->rebuildContentIndex();
}

- (void)clearContentIndex {
    _serviceEngine->clearContentIndex();
}

@end
