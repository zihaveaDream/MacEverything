#pragma once

// Isolated benchmark builds only. No timers, counters, paths or output in the app.
#ifdef ME_COLLECTOR_METRICS
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdint>

namespace me {
#define ME_COLLECTOR_FIELDS(X) \
    X(old_records) X(fallbacks) X(scan_starts) X(directory_opens) X(operations) \
    X(enumeration_ns) X(merge_ns) X(lock_wait_ns) X(lock_held_ns) \
    X(wal_entries) X(wal_bytes) X(event_batches) X(events)
#define ME_FIELD(name) inline std::atomic<uint64_t> name{0};
namespace collector { ME_COLLECTOR_FIELDS(ME_FIELD) }
#undef ME_FIELD
inline void collectorReset() {
#define ME_FIELD(name) collector::name.store(0, std::memory_order_relaxed);
    ME_COLLECTOR_FIELDS(ME_FIELD)
#undef ME_FIELD
}
inline void collectorPrint(const char* prefix) {
#define ME_FIELD(name) std::printf("%s_" #name "=%llu\n", prefix, \
    static_cast<unsigned long long>(collector::name.load(std::memory_order_relaxed)));
    ME_COLLECTOR_FIELDS(ME_FIELD)
#undef ME_FIELD
}
#undef ME_COLLECTOR_FIELDS
}
#define ME_COUNT(name, value) ::me::collector::name.fetch_add((value), std::memory_order_relaxed)
#define ME_TIMESTAMP(name) const auto name = std::chrono::steady_clock::now()
#define ME_ELAPSED(field, start, end) ME_COUNT(field, std::chrono::duration_cast<std::chrono::nanoseconds>((end) - (start)).count())
#else
#define ME_COUNT(name, value) ((void)0)
#define ME_TIMESTAMP(name) ((void)0)
#define ME_ELAPSED(field, start, end) ((void)0)
#endif
