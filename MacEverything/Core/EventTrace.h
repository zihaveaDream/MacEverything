#pragma once

// Isolated latency tests only. No environment lookups or per-path timestamps
// are present in the application or in ordinary test builds.
#ifdef ME_EVENT_TRACE
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <string_view>

namespace me::eventTrace {
inline int64_t now() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
inline thread_local int64_t callbackStart;
inline void report(std::string_view path, uint64_t id, int64_t received, int64_t queued,
                   int64_t started, int64_t applied, int64_t notified) {
    auto file = path.substr(path.rfind('/') + 1);
    if (!file.starts_with("latency_probe_") && !file.starts_with("burst_probe_")) return;
    std::printf("event file=%.*s id=%llu received_ns=%lld queued_ns=%lld "
                "started_ns=%lld applied_ns=%lld notified_ns=%lld\n",
                static_cast<int>(file.size()), file.data(), id, received, queued, started, applied, notified);
}
inline unsigned latencyMs() {
    const char* value = std::getenv("ME_EVENT_LATENCY_MS");
    if (value && std::string_view(value) == "50") return 50;
    if (value && std::string_view(value) == "100") return 100;
    return 300;
}
}
#endif
