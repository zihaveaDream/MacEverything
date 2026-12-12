#include "SearchEngine.h"
#include "StringUtils.h"
#include <algorithm>
#include <cassert>
#include <cctype>
#include <dispatch/dispatch.h>
#include <span>
#include <thread>

// ---------------------------------------------------------------------------
// Trigram posting list intersection utilities
// ---------------------------------------------------------------------------

namespace {
// Recheck membership in the same folded names used to build the postings.
// Keep trigram false positives for the normal matcher, including repeated
// trigrams. Longer names would initialize the worker's 2 MiB bitmap.
bool intersectShortNames(std::vector<uint32_t>& ids, const StringPool& names,
                         std::span<const Trigram> keys) {
    for (auto id : ids) {
        if (!names.isLive(id) || names.length(id) > 32) return false;
    }
    std::erase_if(ids, [&](uint32_t id) {
        const auto grams = ContentIndex::extractTrigrams(names.str(id));
        for (auto key : keys) {
            if (std::find(grams.begin(), grams.end(), key) == grams.end()) return true;
        }
        return false;
    });
    return true;
}

// The output cursor cannot overtake the read cursor, so no second vector
// is needed. Skip long runs in skewed lists, scan similar-sized lists once.
std::vector<uint32_t> intersectOrdered(std::vector<const std::vector<uint32_t>*>& postings,
                                       const StringPool* indexedNames = nullptr,
                                       std::span<const Trigram> keys = {}) {
    std::sort(postings.begin(), postings.end(),
              [](auto a, auto b) { return a->size() < b->size(); });
    auto result = *postings.front();
    for (size_t i = 1; i < postings.size() && !result.empty(); ++i) {
        const auto& other = *postings[i];
        const bool skewed = other.size() / result.size() >= 32;
        // A few short names cost less to check than many cold binary
        // searches. The remaining lists are at least as long as this one.
        if (indexedNames && skewed && result.size() <= 8 && postings.size() - i >= 4 &&
            intersectShortNames(result, *indexedNames, keys)) break;

        auto right = other.begin();
        size_t kept = 0;
        for (const auto id : result) {
            if (right == other.end()) break;
            if (*right < id) {
                if (skewed) right = std::lower_bound(right, other.end(), id);
                else while (right != other.end() && *right < id) ++right;
                if (right == other.end()) break;
            }
            if (*right == id) {
                result[kept++] = id;
                ++right;
            }
        }
        result.resize(kept);
    }
    return result;
}
}

std::vector<uint32_t> SearchEngine::intersectPostingLists(
    const std::unordered_map<Trigram, std::vector<uint32_t>>& index,
    const std::string& keyword,
    bool& allFound, size_t universe, size_t* lowerBound, const StringPool* indexedNames) {
    allFound = true;
    // extractTrigrams already returns deduplicated trigrams.
    auto keyTrigrams = ContentIndex::extractTrigrams(keyword);
    if (keyTrigrams.empty()) { allFound = false; return {}; }

    std::vector<const std::vector<uint32_t>*> postings;
    postings.reserve(keyTrigrams.size());
    for (Trigram t : keyTrigrams) {
        auto it = index.find(t);
        if (it == index.end()) { allFound = false; return {}; }
        postings.push_back(&it->second);
    }

    if (lowerBound) {
        // An ID misses the intersection only if at least one list omits it.
        // Even disjoint omissions may leave too many IDs for the index route.
        size_t minimum = universe;
        for (auto* list : postings) {
            const size_t missing = universe - std::min(universe, list->size());
            minimum -= std::min(minimum, missing);
        }
        *lowerBound = minimum;
        if (minimum > universe / 10) return {};
    }
    return intersectOrdered(postings, indexedNames, keyTrigrams);
}

std::vector<uint32_t> SearchEngine::intersectPostingListsMulti(
    const std::unordered_map<Trigram, std::vector<uint32_t>>& index,
    const std::vector<std::string>& segments,
    bool& allFound) {
    allFound = true;
    // Collect trigrams from all segments, dedup via thread_local bitmap
    static constexpr size_t kBitmapSize = 1 << 24;
    thread_local std::vector<bool> seen(kBitmapSize, false);
    thread_local std::vector<Trigram> dirty;
    for (auto t : dirty) seen[t] = false;
    dirty.clear();

    std::vector<Trigram> allTrigrams;
    for (const auto& seg : segments) {
        auto segTrigrams = ContentIndex::extractTrigrams(seg);
        for (Trigram t : segTrigrams) {
            if (!seen[t]) {
                seen[t] = true;
                dirty.push_back(t);
                allTrigrams.push_back(t);
            }
        }
    }
    if (allTrigrams.empty()) { allFound = false; return {}; }

    std::vector<const std::vector<uint32_t>*> postings;
    for (Trigram t : allTrigrams) {
        auto it = index.find(t);
        if (it == index.end()) { allFound = false; return {}; }
        postings.push_back(&it->second);
    }

    return intersectOrdered(postings);
}

std::vector<uint32_t> SearchEngine::unionPostingListsMulti(
    const std::unordered_map<Trigram, std::vector<uint32_t>>& index,
    const std::vector<std::string>& segments) {
    // For each segment, intersect its trigrams to get that segment's candidates.
    // Then UNION across all segments. This is safe for both AND and OR semantics
    // from FilteredRE2 — wider than pure intersection but never drops results.
    std::vector<uint32_t> result;
    for (const auto& seg : segments) {
        bool allFound = false;
        auto segCands = intersectPostingLists(index, seg, allFound);
        if (!allFound) continue;  // skip atoms with no trigram coverage
        if (result.empty()) {
            result = std::move(segCands);
        } else {
            std::vector<uint32_t> merged;
            merged.reserve(result.size() + segCands.size());
            std::set_union(result.begin(), result.end(),
                           segCands.begin(), segCands.end(),
                           std::back_inserter(merged));
            result = std::move(merged);
        }
    }
    return result;
}

// ---------------------------------------------------------------------------
// Name trigram index build / add / remove
// ---------------------------------------------------------------------------

namespace {
using TrigramIndex = std::unordered_map<Trigram, std::vector<uint32_t>>;

// Bulk input is ordered by ID. Repeated trigrams from one string therefore
// always refer to the last posting. This also avoids allocating a per-string
// result buffer or a 2 MiB bitmap on each dispatch worker.
void appendOrderedTrigrams(TrigramIndex& index, std::string_view text, uint32_t id) {
    if (text.size() < 3) return;
    auto fold = [](unsigned char byte) { return static_cast<uint8_t>(std::tolower(byte)); };
    uint8_t a = fold(text[0]), b = fold(text[1]);
    for (size_t i = 2; i < text.size(); ++i) {
        const auto c = fold(text[i]);
        auto& list = index[ContentIndex::makeTrigram(a, b, c)];
        if (list.empty() || list.back() != id) list.push_back(id);
        a = b;
        b = c;
    }
}
}

SearchEngine::SecondaryIndices SearchEngine::buildSecondaryIndices(
    const std::vector<uint8_t>& types, const StringPool& names,
    const StringPool& originals, const StringPool& paths, bool allowParallel) const {
    SecondaryIndices result;
    // One owner per table. No per-shard dictionaries or extra copies at merge.
    auto build = [&](size_t task) {
        switch (task) {
        case 0:
            result.names = buildTrigramIndexFromData(types, names);
            break;
        case 1:
            if (options_.enablePinyinInitials) {
                result.initials = buildPinyinInitialsPoolFromData(originals);
                result.pinyin = buildTrigramIndexFromData(types, result.initials);
            }
            break;
        case 2:
            if (options_.enablePathTrigramIndex)
                result.paths = buildPathTrigramIndexFromData(paths);
            result.extensions = buildExtensionIndexFromData(types, names);
            break;
        case 3:
            result.bigrams = buildCJKBigramIndexFromData(types, names);
            break;
        }
    };
    // Let only one engine fan out at once when multiple volumes reconnect.
    static std::atomic_flag parallelBuild;
    constexpr size_t tasks = 4;
    if (allowParallel && types.size() >= 4096 && std::thread::hardware_concurrency() >= tasks &&
        !parallelBuild.test_and_set(std::memory_order_acquire)) {
        dispatch_apply(tasks, dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0),
                       ^(size_t task) { build(task); });
        parallelBuild.clear(std::memory_order_release);
    } else {
        for (size_t i = 0; i < tasks; ++i) build(i);
    }
#if defined(DEBUG) || defined(ME_VALIDATE_POSTINGS)
    auto verify = [](const auto& table) {
        for (const auto& [key, ids] : table)
            assert(std::adjacent_find(ids.begin(), ids.end(), std::greater_equal<uint32_t>{}) == ids.end());
    };
    verify(result.names);
    verify(result.pinyin);
    verify(result.paths);
    verify(result.extensions);
    verify(result.bigrams);
#endif
    return result;
}

void SearchEngine::installSecondaryIndices(SecondaryIndices&& indices) {
    nameTrigramIndex_.swap(indices.names);
    std::swap(pinyinInitialsPool_, indices.initials);
    pinyinInitialsTrigramIndex_.swap(indices.pinyin);
    pathTrigramIndex_.swap(indices.paths);
    extensionIndex_.swap(indices.extensions);
    cjkBigramIndex_.swap(indices.bigrams);
}

std::unordered_map<Trigram, std::vector<uint32_t>>
SearchEngine::buildTrigramIndexFromData(const std::vector<uint8_t>& types,
                                        const StringPool& namePool) {
    TrigramIndex index;
    for (uint32_t i = 0; i < namePool.entryCount(); ++i)
        if (types[i] != 0) appendOrderedTrigrams(index, namePool.view(i), i);
    return index;
}

StringPool SearchEngine::buildPinyinInitialsPoolFromData(const StringPool& origNamePool) {
    StringPool pool;
    const auto n = origNamePool.entryCount();
    pool.reserve(origNamePool.rawSize(), n + std::min(n / 64, 2048u));
    for (uint32_t i = 0; i < origNamePool.entryCount(); i++) {
        const auto name = origNamePool.view(i);
        if (std::any_of(name.begin(), name.end(), [](unsigned char c) { return c >= 128; }))
            pool.append(me::mandarinInitialsKey(std::string(name)));
        else
            pool.append("");
    }
    return pool;
}

void SearchEngine::addPinyinInitialsForRecord(uint32_t idx) {
    if (!options_.enablePinyinInitials) return;
    if (idx >= pinyinInitialsPool_.entryCount()) return;
    auto len = pinyinInitialsPool_.length(idx);
    if (len == 0) return;
    auto trigrams = ContentIndex::extractTrigrams(std::string(pinyinInitialsPool_.data(idx), len));
    std::sort(trigrams.begin(), trigrams.end());
    trigrams.erase(std::unique(trigrams.begin(), trigrams.end()), trigrams.end());

    for (Trigram t : trigrams) {
        auto& list = pinyinInitialsTrigramIndex_[t];
        auto pos = std::lower_bound(list.begin(), list.end(), idx);
        list.insert(pos, idx);
    }
}

void SearchEngine::removePinyinInitialsForRecord(uint32_t idx) {
    if (!options_.enablePinyinInitials) return;
    if (idx >= pinyinInitialsPool_.entryCount() || !pinyinInitialsPool_.isLive(idx)) return;
    auto trigrams = ContentIndex::extractTrigrams(
        std::string(pinyinInitialsPool_.data(idx), pinyinInitialsPool_.length(idx)));
    std::sort(trigrams.begin(), trigrams.end());
    trigrams.erase(std::unique(trigrams.begin(), trigrams.end()), trigrams.end());
    for (Trigram t : trigrams) {
        auto it = pinyinInitialsTrigramIndex_.find(t);
        if (it != pinyinInitialsTrigramIndex_.end()) {
            auto& list = it->second;
            auto pos = std::lower_bound(list.begin(), list.end(), idx);
            if (pos != list.end() && *pos == idx) {
                list.erase(pos);
            }
            if (list.empty()) {
                pinyinInitialsTrigramIndex_.erase(it);
            }
        }
    }
}

void SearchEngine::addTrigramsForRecord(uint32_t idx, const char* data, uint16_t len) {
    auto trigrams = ContentIndex::extractTrigrams(std::string(data, len));
    // P-2 fix: sort+unique instead of unordered_set
    std::sort(trigrams.begin(), trigrams.end());
    trigrams.erase(std::unique(trigrams.begin(), trigrams.end()), trigrams.end());

    for (Trigram t : trigrams) {
        auto& list = nameTrigramIndex_[t];
        // Insert in sorted position to maintain sorted posting lists
        auto pos = std::lower_bound(list.begin(), list.end(), idx);
        list.insert(pos, idx);
    }
}

void SearchEngine::removeTrigramsForRecord(uint32_t idx) {
    if (idx >= namePool_.entryCount() || !namePool_.isLive(idx)) return;
    // Recompute trigrams from namePool_ instead of storing per-record lists
    auto trigrams = ContentIndex::extractTrigrams(std::string(namePool_.data(idx), namePool_.length(idx)));
    std::sort(trigrams.begin(), trigrams.end());
    trigrams.erase(std::unique(trigrams.begin(), trigrams.end()), trigrams.end());
    for (Trigram t : trigrams) {
        auto it = nameTrigramIndex_.find(t);
        if (it != nameTrigramIndex_.end()) {
            auto& list = it->second;
            // Binary search in sorted list
            auto pos = std::lower_bound(list.begin(), list.end(), idx);
            if (pos != list.end() && *pos == idx) {
                list.erase(pos);
            }
            if (list.empty()) {
                nameTrigramIndex_.erase(it);
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Extension index build / add / remove
// ---------------------------------------------------------------------------

/// Extract lowercase extension from name data. Returns empty string if no dot.
static std::string extractExtFromName(const char* data, uint16_t len) {
    int dotPos = -1;
    for (int i = static_cast<int>(len) - 1; i >= 0; --i) {
        if (data[i] == '.') { dotPos = i; break; }
    }
    if (dotPos < 0 || dotPos == static_cast<int>(len) - 1) return {};
    // namePool_ stores lowercase names already
    return std::string(data + dotPos + 1, len - dotPos - 1);
}

std::unordered_map<std::string, std::vector<uint32_t>>
SearchEngine::buildExtensionIndexFromData(const std::vector<uint8_t>& types,
                                           const StringPool& namePool) {
    std::unordered_map<std::string, std::vector<uint32_t>> index;
    for (uint32_t i = 0; i < namePool.entryCount(); i++) {
        if (types[i] == 0 || !namePool.isLive(i)) continue;
        std::string ext = extractExtFromName(namePool.data(i), namePool.length(i));
        if (!ext.empty()) {
            index[ext].push_back(i);
        }
    }
    // Posting lists are already in order since we iterate i = 0..N
    return index;
}

void SearchEngine::extendSecondaryIndices(SecondaryIndices& indices, uint32_t first,
                                          const std::vector<SecondaryTail>& rows) const {
    uint32_t id = first;
    for (const auto& row : rows) {
        if (options_.enablePinyinInitials) {
            const auto key = me::mandarinInitialsKey(row.original);
            indices.initials.append(key);
            appendOrderedTrigrams(indices.pinyin, key, id);
        }
        if (row.live) {
            appendOrderedTrigrams(indices.names, row.name, id);
            auto ext = extractExtFromName(row.name.data(), row.name.size());
            if (!ext.empty()) indices.extensions[ext].push_back(id);
            for (const auto bg : extractCJKBigrams(row.name.data(), row.name.size()))
                indices.bigrams[bg].push_back(id);
        }
        ++id;
    }
}

void SearchEngine::addExtensionForRecord(uint32_t idx) {
    if (idx >= namePool_.entryCount() || !namePool_.isLive(idx)) return;
    std::string ext = extractExtFromName(namePool_.data(idx), namePool_.length(idx));
    if (ext.empty()) return;
    auto& list = extensionIndex_[ext];
    auto pos = std::lower_bound(list.begin(), list.end(), idx);
    list.insert(pos, idx);
}

void SearchEngine::removeExtensionForRecord(uint32_t idx) {
    if (idx >= namePool_.entryCount() || !namePool_.isLive(idx)) return;
    std::string ext = extractExtFromName(namePool_.data(idx), namePool_.length(idx));
    if (ext.empty()) return;
    auto it = extensionIndex_.find(ext);
    if (it != extensionIndex_.end()) {
        auto& list = it->second;
        auto pos = std::lower_bound(list.begin(), list.end(), idx);
        if (pos != list.end() && *pos == idx) {
            list.erase(pos);
        }
        if (list.empty()) {
            extensionIndex_.erase(it);
        }
    }
}

// ---------------------------------------------------------------------------
// Path trigram index build / add / remove
// ---------------------------------------------------------------------------

std::unordered_map<Trigram, std::vector<uint32_t>>
SearchEngine::buildPathTrigramIndexFromData(const StringPool& pathPool) {
    std::unordered_map<Trigram, std::vector<uint32_t>> index;
    for (uint32_t pi = 0; pi < pathPool.entryCount(); pi++) {
        if (!pathPool.isLive(pi)) continue;
        appendOrderedTrigrams(index, lowerPathStr(pathPool, pi), pi);
    }
    return index;
}

std::vector<std::vector<uint32_t>>
SearchEngine::buildPathIdxToRecordsFromData(const std::vector<uint8_t>& types,
                                            const std::vector<uint32_t>& pathIndices,
                                            uint32_t pathPoolSize) {
    std::vector<std::vector<uint32_t>> mapping(pathPoolSize);
    for (size_t i = 0; i < types.size(); i++) {
        if (types[i] == 0) continue;
        uint32_t pi = pathIndices[i];
        if (pi < mapping.size()) {
            mapping[pi].push_back(static_cast<uint32_t>(i));
        }
    }
    // The scan emits each live ID once, in increasing order.
    return mapping;
}

std::vector<uint32_t> SearchEngine::sortedDirectories(const StringPool& paths) {
    std::vector<uint32_t> ids(paths.entryCount());
    if (ids.empty()) return ids;
    // Fold once per path, not once per comparison. Only IDs survive the build.
    StringPool keys;
    keys.reserve(paths.rawSize(), paths.entryCount());
    for (uint32_t i = 0; i < ids.size(); ++i) {
        ids[i] = i;
        keys.append(directoryKey(paths, i));
    }
    std::sort(ids.begin(), ids.end(), [&](uint32_t a, uint32_t b) { return keys.view(a) < keys.view(b); });
    return ids;
}

void SearchEngine::appendDirectory(uint32_t pathIdx) {
    directoryRuns_.push_back({pathIdx});
    while (directoryRuns_.size() >= 2) {
        auto& previous = directoryRuns_[directoryRuns_.size() - 2];
        auto& current = directoryRuns_.back();
        if (previous.size() > current.size()) break;
        const auto split = previous.size();
        previous.insert(previous.end(), current.begin(), current.end());
        std::inplace_merge(previous.begin(), previous.begin() + split, previous.end(),
            [&](uint32_t a, uint32_t b) {
                return directoryKey(pathPool_, a) < directoryKey(pathPool_, b);
            });
        directoryRuns_.pop_back();
    }
}

void SearchEngine::rebuildPathIdxToRecords() {
    ++subtreeGeneration_;
    mappedRecords_ = 0;
    directoryRuns_.clear();
    if (!options_.enablePathTrigramIndex) {
        pathIdxToRecords_.clear();
        return;
    }
    pathIdxToRecords_ = buildPathIdxToRecordsFromData(types_, pathIndices_, pathPool_.entryCount());
    for (const auto& list : pathIdxToRecords_) mappedRecords_ += list.size();
    if (!pathIdxToRecords_.empty()) directoryRuns_.push_back(sortedDirectories(pathPool_));
}

void SearchEngine::addPathTrigramsForRecord(uint32_t idx) {
    ++subtreeGeneration_;
    if (!options_.enablePathTrigramIndex || idx >= pathIndices_.size()) return;
    const uint32_t pi = pathIndices_[idx];
    while (pi >= pathIdxToRecords_.size()) {
        appendDirectory(static_cast<uint32_t>(pathIdxToRecords_.size()));
        pathIdxToRecords_.emplace_back();
    }
    if (types_[idx] == 0) return;
    // All callers append to the SoA before publishing the new ID.
    pathIdxToRecords_[pi].push_back(idx);
    ++mappedRecords_;
}

void SearchEngine::removePathTrigramsForRecord(uint32_t idx) {
    ++subtreeGeneration_;
    if (!options_.enablePathTrigramIndex || idx >= pathIndices_.size()) return;
    const uint32_t pi = pathIndices_[idx];
    if (pi >= pathIdxToRecords_.size()) return;
    auto& list = pathIdxToRecords_[pi];
    auto pos = std::lower_bound(list.begin(), list.end(), idx);
    if (pos != list.end() && *pos == idx) {
        list.erase(pos);
        --mappedRecords_;
    }
}

void SearchEngine::ensurePathTrigramsForPathIdx(uint32_t pathIdx) {
    if (!options_.enablePathTrigramIndex) return;
    // Check if this pathIdx already has entries in pathTrigramIndex_
    std::string lowerPath = lowerPathStr(pathPool_, pathIdx);
    auto trigrams = ContentIndex::extractTrigrams(lowerPath);
    std::sort(trigrams.begin(), trigrams.end());
    trigrams.erase(std::unique(trigrams.begin(), trigrams.end()), trigrams.end());
    for (Trigram t : trigrams) {
        auto& list = pathTrigramIndex_[t];
        auto pos = std::lower_bound(list.begin(), list.end(), pathIdx);
        if (pos == list.end() || *pos != pathIdx) {
            list.insert(pos, pathIdx);
        }
    }
}

// ---------------------------------------------------------------------------
// CJK Bigram Index
// ---------------------------------------------------------------------------

bool SearchEngine::isCJKCodepoint(uint32_t cp) {
    return (cp >= 0x3400 && cp <= 0x4DBF) ||   // CJK Unified Ideographs Extension A
           (cp >= 0x4E00 && cp <= 0x9FFF) ||   // CJK Unified Ideographs
           (cp >= 0xF900 && cp <= 0xFAFF);     // CJK Compatibility Ideographs
}

// Decode UTF-8 character, return codepoint and advance pointer.
// Returns 0 on error.
static uint32_t decodeUTF8(const char* data, size_t len, size_t& pos) {
    if (pos >= len) return 0;
    uint8_t b0 = static_cast<uint8_t>(data[pos]);
    if (b0 < 0x80) { pos++; return b0; }
    if ((b0 & 0xE0) == 0xC0 && pos + 1 < len) {
        uint32_t cp = (b0 & 0x1F) << 6 | (static_cast<uint8_t>(data[pos+1]) & 0x3F);
        pos += 2; return cp;
    }
    if ((b0 & 0xF0) == 0xE0 && pos + 2 < len) {
        uint32_t cp = (b0 & 0x0F) << 12 | (static_cast<uint8_t>(data[pos+1]) & 0x3F) << 6
                      | (static_cast<uint8_t>(data[pos+2]) & 0x3F);
        pos += 3; return cp;
    }
    if ((b0 & 0xF8) == 0xF0 && pos + 3 < len) {
        uint32_t cp = (b0 & 0x07) << 18 | (static_cast<uint8_t>(data[pos+1]) & 0x3F) << 12
                      | (static_cast<uint8_t>(data[pos+2]) & 0x3F) << 6
                      | (static_cast<uint8_t>(data[pos+3]) & 0x3F);
        pos += 4; return cp;
    }
    pos++; return 0;  // invalid
}

std::vector<uint64_t> SearchEngine::extractCJKBigrams(const char* data, uint16_t len) {
    std::vector<uint64_t> result;
    uint32_t previous = 0;
    size_t pos = 0;
    while (pos < len) {
        const uint32_t cp = decodeUTF8(data, len, pos);
        if (!isCJKCodepoint(cp)) {
            previous = 0;
            continue;
        }
        if (previous) result.push_back((static_cast<uint64_t>(previous) << 32) | cp);
        previous = cp;
    }
    // Deduplicate
    std::sort(result.begin(), result.end());
    result.erase(std::unique(result.begin(), result.end()), result.end());
    return result;
}

void SearchEngine::addCJKBigramsForRecord(uint32_t idx, const char* data, uint16_t len) {
    auto bigrams = extractCJKBigrams(data, len);
    for (uint64_t bg : bigrams) {
        auto& list = cjkBigramIndex_[bg];
        auto pos = std::lower_bound(list.begin(), list.end(), idx);
        if (pos == list.end() || *pos != idx) {
            list.insert(pos, idx);
        }
    }
}

void SearchEngine::removeCJKBigramsForRecord(uint32_t idx, const char* data, uint16_t len) {
    auto bigrams = extractCJKBigrams(data, len);
    for (uint64_t bg : bigrams) {
        auto it = cjkBigramIndex_.find(bg);
        if (it == cjkBigramIndex_.end()) continue;
        auto& list = it->second;
        auto pos = std::lower_bound(list.begin(), list.end(), idx);
        if (pos != list.end() && *pos == idx) {
            list.erase(pos);
            if (list.empty()) cjkBigramIndex_.erase(it);
        }
    }
}

std::unordered_map<uint64_t, std::vector<uint32_t>> SearchEngine::buildCJKBigramIndexFromData(
    const std::vector<uint8_t>& types, const StringPool& namePool) {
    std::unordered_map<uint64_t, std::vector<uint32_t>> index;
    for (uint32_t i = 0; i < namePool.entryCount(); i++) {
        if (i >= types.size() || types[i] == 0) continue;
        if (!namePool.isLive(i)) continue;
        auto bigrams = extractCJKBigrams(namePool.data(i), namePool.length(i));
        for (uint64_t bg : bigrams) {
            index[bg].push_back(i);
        }
    }
    return index;
}

// ---------------------------------------------------------------------------
// Dirty page tracking
// ---------------------------------------------------------------------------

void SearchEngine::markPageDirty(uint32_t recordIndex) {
    uint32_t page = recordIndex / kRecordsPerPage;
    if (page < dirtyPages_.size()) {
        dirtyPages_[page] = true;
    }
}

std::vector<uint32_t> SearchEngine::getDirtyPageNumbers() const {
    std::shared_lock lock(mutex_);
    std::vector<uint32_t> result;
    for (size_t i = 0; i < dirtyPages_.size(); i++) {
        if (dirtyPages_[i]) result.push_back(static_cast<uint32_t>(i));
    }
    return result;
}

void SearchEngine::clearDirtyPages() {
    std::unique_lock lock(mutex_);
    std::fill(dirtyPages_.begin(), dirtyPages_.end(), false);
}
