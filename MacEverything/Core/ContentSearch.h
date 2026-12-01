#pragma once
#include "ContentIndex.h"
#include "SearchEngine.h"
#include "DispatchSupport.h"
#include <algorithm>

struct VerifiedContentResult {
    std::string fileName, filePath, snippet;
    uint32_t matchOffset = 0;
    uint8_t fileType = 0;
};

inline bool contentPathInScope(const std::string& path, const std::vector<std::string>& roots,
                               const std::vector<std::string>& excluded) {
    auto inside = [&](std::string_view root) {
        while (root.size() > 1 && root.back() == '/') root.remove_suffix(1);
        return !root.empty() && root.front() == '/' && (path == root
            || (root == "/" ? path.starts_with('/') : path.size() > root.size()
                && path.compare(0, root.size(), root) == 0 && path[root.size()] == '/'));
    };
    return (roots.empty() || std::any_of(roots.begin(), roots.end(), inside))
        && std::none_of(excluded.begin(), excluded.end(), inside);
}

/// Share verified content results between GUI and HTTP. Scope filtering happens
/// before I/O, and the output limit applies AFTER snippet verification. Batches
/// bound speculative file reads and provide session cancellation checkpoints.
inline std::vector<VerifiedContentResult> searchFileContents(
    const SearchEngine& engine, const ContentIndex& index, const std::string& keyword,
    uint32_t limit, const std::vector<std::string>& roots = {},
    const std::vector<std::string>& excluded = {}, uint64_t sessionID = 0) {
    auto session = engine.acquireSessionGeneration(sessionID);
    auto generation = session.first;
    const auto expected = session.second;
    auto cancelled = [&] { return generation->load(std::memory_order_relaxed) != expected; };
    auto candidates = index.queryCandidates(keyword);
    if (cancelled()) return {};
    std::vector<VerifiedContentResult> results;
    results.reserve(std::min<size_t>(limit ? limit : 512, candidates.size()));
    constexpr size_t batchSize = 32;
    for (size_t start = 0; start < candidates.size() && (!limit || results.size() < limit); start += batchSize) {
        if (cancelled()) return {};
        const size_t end = std::min(start + batchSize, candidates.size());
        std::vector<VerifiedContentResult> batch;
        batch.reserve(end - start);
        for (size_t i = start; i < end; ++i) {
            const auto record = engine.getRecord(candidates[i]);
            if (!record.type) continue;
            const auto path = SearchEngine::makeFullPath(record.path, record.name);
            if (contentPathInScope(path, roots, excluded)) {
                batch.push_back({record.name, path, {}, 0, record.type});
            }
        }
        // A raw pointer avoids copying the vector into an Objective-C block.
        auto* rows = batch.data();
        dispatch_apply(batch.size(), searchDispatchQueue(), ^(size_t i) {
            if (generation->load(std::memory_order_relaxed) == expected) {
                rows[i].snippet = ContentIndex::generateSnippet(rows[i].filePath, keyword, rows[i].matchOffset);
            }
        });
        if (cancelled()) return {};
        for (auto& row : batch) {
            if (row.snippet.empty()) continue;
            results.push_back(std::move(row));
            if (limit && results.size() == limit) break;
        }
    }
    return results;
}
