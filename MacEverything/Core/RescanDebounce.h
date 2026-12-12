#pragma once
// ═══════════════════════════════════════════════════════
//  RescanDebounce — pure-function helpers for coalescing
//  MustScanSubDirs rescan requests.
//  Header-only so tests can include directly.
// ═══════════════════════════════════════════════════════

#include <set>
#include <iterator>
#include <string>
#include <vector>
#include <unordered_map>
#include <chrono>
#include <algorithm>

/// Returns true if `child` is the same path as `parent` or a descendant of it.
/// Correctly handles the root path "/" and path boundaries
/// (e.g. "/Users" does NOT subsume "/Users2").
inline bool isPathSubsumedBy(const std::string& child, const std::string& parent) {
    if (child == parent) return true;
    if (parent == "/") return true;  // root subsumes all absolute paths
    return child.size() > parent.size()
        && child.compare(0, parent.size(), parent) == 0
        && child[parent.size()] == '/';
}

/// Sort directory keys with a trailing separator so each parent's descendants
/// are contiguous. In plain path order "/a-" could hide "/a" from "/a/b".
inline std::vector<std::string> minimizeRescanPaths(std::vector<std::string> paths) {
    std::erase(paths, "");
    for (auto& path : paths) {
        while (path.size() > 1 && path.back() == '/') path.pop_back();
        if (path != "/") path.push_back('/');
    }
    std::sort(paths.begin(), paths.end());
    size_t kept = 0;
    for (size_t i = 0; i < paths.size(); ++i) {
        if (kept && paths[i].starts_with(paths[kept - 1])) continue;
        if (i != kept) paths[kept] = std::move(paths[i]);
        ++kept;
    }
    paths.resize(kept);
    for (auto& path : paths) {
        if (path.size() > 1) path.pop_back();
    }
    std::sort(paths.begin(), paths.end()); // Preserve existing callback order.
    return paths;
}

inline std::set<std::string> mergeRescanPaths(
    const std::set<std::string>& pending,
    const std::vector<std::string>& newPaths)
{
    if (newPaths.empty()) return pending;
    std::vector<std::string> paths;
    paths.reserve(pending.size() + newPaths.size());
    paths.insert(paths.end(), pending.begin(), pending.end());
    paths.insert(paths.end(), newPaths.begin(), newPaths.end());
    paths = minimizeRescanPaths(std::move(paths));
    return {std::make_move_iterator(paths.begin()), std::make_move_iterator(paths.end())};
}

/// Returns true if the given path was rescanned too recently
/// (within `throttleIntervalSec` seconds).
inline bool shouldThrottleRescan(
    const std::string& path,
    const std::unordered_map<std::string,
        std::chrono::steady_clock::time_point>& lastRescanTime,
    double throttleIntervalSec)
{
    auto it = lastRescanTime.find(path);
    if (it == lastRescanTime.end()) return false;

    auto elapsed = std::chrono::steady_clock::now() - it->second;
    return std::chrono::duration<double>(elapsed).count() < throttleIntervalSec;
}
