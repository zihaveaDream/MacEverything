#pragma once
#include "FileRecord.h"
#include <functional>
#include <utility>
#include <vector>

class SearchEngine;

// Internal reconciliation helpers. The caller serializes filesystem changes
// and discards a partial diff if the engine changes between batches.
struct SubtreeRecords {
    // ID and metadata are sampled under one read lock across compaction.
    static std::pair<uint32_t, FileRecord> lookup(const SearchEngine&, const std::string& path);
    using Visitor = std::function<bool(uint32_t, const FileRecord&)>;
    static bool visit(const SearchEngine& engine, const std::vector<std::string>& roots,
                      const Visitor& visitor);

    // A delayed event for the old casing must not erase the new spelling.
    static uint32_t removeExact(SearchEngine& engine, const std::string& path, bool* more = nullptr);
};
