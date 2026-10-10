// Read an isolated copy of an existing cache; never run against a live database.
#include "IndexPersistence.h"
#include <chrono>
#include <iostream>
#include <filesystem>
int main(int argc, char** argv) {
    if (argc != 2) return 2;
    const std::string base = std::string(argv[1]) + "/index";
    if (!std::filesystem::exists(base + ".v6")) return 2;
    auto engine = std::make_shared<SearchEngine>();
    IndexPersistence persistence(engine, base + ".bin", base + ".wal", base + ".pages", base + ".ptable", base + ".v6");
    const auto start = std::chrono::steady_clock::now();
    persistence.load();
    const auto ready = std::chrono::steady_clock::now();
    const auto hits = engine->query("MacEverything", 100);
    const auto searched = std::chrono::steady_clock::now();
    engine->completePhase2();
    const auto complete = std::chrono::steady_clock::now();
    const auto indexedHits = engine->query("MacEverything", 100);
    const auto end = std::chrono::steady_clock::now();
    auto ms = [](auto a, auto b) { return std::chrono::duration<double, std::milli>(b-a).count(); };
    std::cout << "live_records=" << engine->liveRecordCount()
              << "\ncache_and_wal_ms=" << ms(start, ready)
              << "\nfirst_query_ms=" << ms(ready, searched)
              << "\nsecondary_indices_ms=" << ms(searched, complete)
              << "\nindexed_query_ms=" << ms(complete, end)
              << "\nquery_results=" << hits.size() << '/' << indexedHits.size() << '\n';
    return hits.empty() || indexedHits.empty();
}
