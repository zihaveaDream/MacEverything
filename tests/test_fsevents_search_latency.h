#pragma once
// ═══════════════════════════════════════════════════════
//  Part 76: FSEvents → SearchEngine Latency Test
//  Measures the end-to-end time from file creation on disk
//  to the file being searchable via SearchEngine::query().
//  Pipeline: file create → FSEvents → ServiceEngine → batchMutate → queryable
//
//  NOTE: FileSystemWatcher uses kFSEventStreamCreateFlagIgnoreSelf,
//  so files must be created from a child process to generate events.
// ═══════════════════════════════════════════════════════

#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include "../MacEverything/Core/EventTrace.h"

extern char** environ;

#ifdef ME_EVENT_TRACE
// A separate sustained workload follows the 100 independent samples. A
// child writes at ~100 files/s; the parent measures CPU and drain time.
static void measureEventBurst(const std::string& root, const SearchEngine& engine,
                              const std::atomic<unsigned>& notifications) {
    const auto initialNotifications = notifications.load();
    auto cpuMs = [] {
        struct rusage usage {};
        getrusage(RUSAGE_SELF, &usage);
        return 1000.0 * (usage.ru_utime.tv_sec + usage.ru_stime.tv_sec)
             + 0.001 * (usage.ru_utime.tv_usec + usage.ru_stime.tv_usec);
    };
    const auto cpuStart = cpuMs();
    const auto start = std::chrono::steady_clock::now();
    constexpr unsigned files = 200;
    const auto number = std::to_string(files);
    char command[] = R"(i=0; while [ "$i" -lt "$2" ]; do
        echo burst > "$1/burst_probe_$i.txt" || exit 1
        i=$((i+1))
        /bin/sleep 0.01
    done)";
    char* argv[] = {(char*)"/bin/sh", (char*)"-c", command, (char*)"burst",
                    const_cast<char*>(root.c_str()), const_cast<char*>(number.c_str()), nullptr};
    pid_t writer;
    int status = 0;
    const bool written = posix_spawn(&writer, "/bin/sh", nullptr, nullptr, argv, environ) == 0 &&
        waitpid(writer, &status, 0) == writer && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    const auto done = std::chrono::steady_clock::now();
    check(written, "Continuous writer completed");
    unsigned next = 0;
    while (written && next < files && std::chrono::steady_clock::now() < done + std::chrono::seconds(5)) {
        const auto path = root + "/burst_probe_" + std::to_string(next) + ".txt";
        if (engine.indexForPath(path) != UINT32_MAX) ++next;
        else std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const auto drained = std::chrono::steady_clock::now();
    std::printf("burst_found=%u burst_pending=%u burst_notifications=%u burst_cpu_ms=%.3f "
                "burst_write_ms=%.3f burst_drain_ms=%.3f\n",
                next, files - next, notifications.load() - initialNotifications, cpuMs() - cpuStart,
                std::chrono::duration<double, std::milli>(done - start).count(),
                std::chrono::duration<double, std::milli>(drained - done).count());
    check(next == files, "Continuous writer events converged");
}
#endif

static void runFSEventsSearchLatencyTest() {
    std::cout << "========================================\n";
    std::cout << "  Part 76: FSEvents → Search Latency\n";
    std::cout << "========================================\n\n";

    const int NUM_FILES = 100;
    const int POLL_INTERVAL_MS = 5;       // 5ms poll interval
    const int TIMEOUT_MS = 5000;          // 5s timeout per file
    const double MAX_ACCEPTABLE_P99_MS = 1000.0;  // P99 should be < 1s

    // ── Setup: create tmpdir with some seed files, start ServiceEngine ──
    auto tmpBase = fs::temp_directory_path() / ("me_latency_test_" + std::to_string(getpid()));
    fs::remove_all(tmpBase);
    fs::create_directories(tmpBase);
    tmpBase = fs::canonical(tmpBase);

    // Seed a file so the directory is non-empty (created before monitoring starts)
    { std::ofstream f(tmpBase / "seed.txt"); f << "seed\n"; }

    std::string cachePath = (tmpBase / "cache").string();
    fs::create_directories(cachePath);

    ServiceConfig config;
    config.scanRoot = tmpBase.string();
    config.cachePath = cachePath;
    config.logPath = (tmpBase / "logs").string();

#ifdef ME_EVENT_TRACE
    std::atomic<unsigned> notifications{0};
#endif
    auto se = std::make_unique<ServiceEngine>(config);
#ifdef ME_EVENT_TRACE
    se->onIndexChanged = [&] { ++notifications; };
#endif

    // Full scan first
    dispatch_semaphore_t scanSem = dispatch_semaphore_create(0);
    se->startFullScan([&](uint32_t, bool) {
        dispatch_semaphore_signal(scanSem);
    });
    long scanResult = dispatch_semaphore_wait(scanSem,
        dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC));
    check(scanResult == 0, "Full scan completed");

    // startMonitoring() is called automatically after full scan completes
    // Wait for FSEvents to settle
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    check(se->isMonitoring(), "FSEvents monitoring started");

    auto engine = se->safeEngine();
    check(engine != nullptr, "SearchEngine available");

    if (!engine) {
        se->shutdown();
        dispatch_release(scanSem);
        fs::remove_all(tmpBase);
        return;
    }

    // ── Run latency measurements ──
    // Files must be created from a child process because FileSystemWatcher
    // uses kFSEventStreamCreateFlagIgnoreSelf (events from same PID are dropped).
    std::vector<double> latencies;
    std::vector<double> returned;
#ifdef ME_EVENT_TRACE
    std::cout << "event_latency_ms=" << me::eventTrace::latencyMs() << "\n";
#endif
    int timeouts = 0;

    std::cout << "  Creating " << NUM_FILES << " files via child process, polling every "
              << POLL_INTERVAL_MS << "ms (timeout " << TIMEOUT_MS << "ms)...\n\n";

    for (int i = 0; i < NUM_FILES; i++) {
        std::string fileName = "latency_probe_" + std::to_string(i) + ".txt";
        std::string filePath = (tmpBase / fileName).string();

        // Create the file from a child process using /bin/sh -c
        auto t0 = std::chrono::steady_clock::now();

        pid_t pid;
        char cmd[] = "echo probe > \"$1\"";
        char* argv[] = {(char*)"/bin/sh", (char*)"-c", cmd, (char*)"probe", filePath.data(), nullptr};
        int spawnErr = posix_spawn(&pid, "/bin/sh", nullptr, nullptr, argv, environ);
        if (spawnErr != 0) {
            std::cout << "    [error] posix_spawn failed: " << strerror(spawnErr) << "\n";
            timeouts++;
            continue;
        }
        int status;
        if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            ++timeouts;
            continue;
        }
        const auto written = std::chrono::steady_clock::now();
        auto previous = written;
        double longestGap = 0;

        // Poll until searchable or timeout
        bool found = false;
        while (true) {
            auto poll = std::chrono::steady_clock::now();
            longestGap = std::max(longestGap, std::chrono::duration<double, std::milli>(poll - previous).count());
            previous = poll;
            auto elapsed = poll - t0;
            double elapsedMs = std::chrono::duration<double, std::milli>(elapsed).count();
            if (elapsedMs > TIMEOUT_MS) break;

            auto curEngine = se->safeEngine();
            auto results = curEngine->query(fileName, 1);
            if (!results.empty()) {
                const auto response = std::chrono::steady_clock::now();
                const auto result = curEngine->getRecord(results.front());
                if (result.name != fileName || result.path != tmpBase.string() || result.type != 1) break;
                found = true;
                latencies.push_back(elapsedMs);
                returned.push_back(std::chrono::duration<double, std::milli>(response - t0).count());
                const auto ns = [](auto point) {
                    return std::chrono::duration_cast<std::chrono::nanoseconds>(point.time_since_epoch()).count();
                };
                std::printf("probe file=%s start_ns=%lld child_done_ns=%lld poll_ns=%lld returned_ns=%lld "
                            "poll_ms=%.6f returned_ms=%.6f max_poll_gap_ms=%.6f\n",
                            fileName.c_str(), ns(t0), ns(written), ns(poll), ns(response),
                            elapsedMs, returned.back(), longestGap);
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(POLL_INTERVAL_MS));
        }

        if (!found) {
            timeouts++;
        }

        // Print progress every 20 files
        if ((i + 1) % 20 == 0) {
            double lastMs = found ? latencies.back() : -1;
            std::cout << "    [" << std::setw(3) << (i + 1) << "/" << NUM_FILES << "] "
                      << (found ? std::to_string((int)lastMs) + " ms" : "TIMEOUT")
                      << "\n";
        }
    }

    // ── Statistics ──
    std::cout << "\n  --- Results ---\n";
    std::cout << "    Files tested:  " << NUM_FILES << "\n";
    std::cout << "    Found:         " << latencies.size() << "\n";
    std::cout << "    Timed out:     " << timeouts << "\n";

    check(timeouts == 0, "All files found within timeout");
    check(!latencies.empty(), "At least one latency measurement");

    if (!latencies.empty()) {
        std::sort(latencies.begin(), latencies.end());
        std::sort(returned.begin(), returned.end());
        const double returnedMedian = returned[returned.size() / 2];
        const double returnedP99 = returned[static_cast<size_t>(returned.size() * 0.99)];
        std::printf("returned_p50_ms=%.6f returned_p99_ms=%.6f\n", returnedMedian, returnedP99);
        check(returnedMedian < 600.0, "Median latency through successful query return < 600ms");
        check(returnedP99 < MAX_ACCEPTABLE_P99_MS, "P99 through successful query return < 1000ms");
        double sum = 0;
        for (double v : latencies) sum += v;
        double mean = sum / latencies.size();
        double minMs = latencies.front();
        double maxMs = latencies.back();
        double median = latencies[latencies.size() / 2];
        double p90 = latencies[(size_t)(latencies.size() * 0.90)];
        double p99 = latencies[(size_t)(latencies.size() * 0.99)];

        std::cout << std::fixed << std::setprecision(1);
        std::cout << "    Min:     " << std::setw(8) << minMs << " ms\n";
        std::cout << "    Max:     " << std::setw(8) << maxMs << " ms\n";
        std::cout << "    Mean:    " << std::setw(8) << mean << " ms\n";
        std::cout << "    Median:  " << std::setw(8) << median << " ms\n";
        std::cout << "    P90:     " << std::setw(8) << p90 << " ms\n";
        std::cout << "    P99:     " << std::setw(8) << p99 << " ms\n";

        // Distribution
        std::cout << "\n    Distribution:\n";
        int buckets[] = {0, 50, 100, 200, 300, 500, 1000, 2000, 5000};
        int numBuckets = sizeof(buckets) / sizeof(buckets[0]);
        for (int b = 0; b < numBuckets - 1; b++) {
            int lo = buckets[b], hi = buckets[b + 1];
            int count = 0;
            for (double v : latencies) {
                if (v >= lo && v < hi) count++;
            }
            if (count > 0) {
                std::string bar(count, '#');
                std::cout << "      " << std::setw(5) << lo << "-" << std::setw(5) << hi
                          << " ms: " << std::setw(3) << count << " " << bar << "\n";
            }
        }

        // Assertions: P99 < 1s (FSEvents latency is ~300ms, allow generous margin)
        check(p99 < MAX_ACCEPTABLE_P99_MS,
              ("P99 latency < " + std::to_string((int)MAX_ACCEPTABLE_P99_MS) + "ms (actual: "
               + std::to_string((int)p99) + "ms)").c_str());

        // Median should be around 300ms (FSEvents coalesce window)
        check(median < 600.0,
              ("Median latency < 600ms (actual: " + std::to_string((int)median) + "ms)").c_str());
    }

#ifdef ME_EVENT_TRACE
    const auto burst = std::getenv("ME_EVENT_BURST");
    if (burst && std::string_view(burst) == "1")
        measureEventBurst(tmpBase.string(), *engine, notifications);
#endif
    // ── Cleanup ──
    se->shutdown();
    dispatch_release(scanSem);
    fs::remove_all(tmpBase);
    std::cout << "\n";
}
