#pragma once
#include <fnmatch.h>

static void runScannerConfigTests() {
    std::cout << "═══ Part 77: Scanner Config Overrides ═══\n\n";

    // Test 1: Explicit system roots remain searchable even when the broad
    // "include system files" switch is off.
    {
        const std::string utilitiesRoot = "/System/Applications/Utilities";
        const std::string terminalPath = utilitiesRoot + "/Terminal.app";
        if (fs::exists(terminalPath)) {
            DirectoryScanner scanner;
            ScanConfig config;
            config.includeSystem = false;
            config.includeAppBundleContents = false;
            scanner.scan(std::vector<std::string>{utilitiesRoot}, config);

            auto results = scanner.takeResults();
            bool foundTerminal = false;
            for (const auto& record : results) {
                if (record.path == utilitiesRoot && record.name == "Terminal.app") {
                    foundTerminal = true;
                    check(record.type == 5, "C77: Terminal.app is indexed as app bundle");
                    break;
                }
            }
            check(foundTerminal, "C77: explicit /System application root overrides system filter");
        } else {
            std::cout << "  Skipping Terminal.app scan override test; path not present\n";
        }
    }

    // Test 2: The broad system filter still applies when no explicit system root exists.
    {
        std::string tmpDir = "/tmp/maceverything_system_filter_test_" + std::to_string(getpid());
        fs::create_directories(tmpDir + "/Library/Caches/test");
        std::ofstream(tmpDir + "/Library/Caches/test/cache.txt") << "cache";

        DirectoryScanner scanner;
        ScanConfig config;
        config.includeSystem = false;
        scanner.scan(std::vector<std::string>{tmpDir}, config);

        auto results = scanner.takeResults();
        bool foundCacheFile = false;
        for (const auto& record : results) {
            if (record.name == "cache.txt") {
                foundCacheFile = true;
                break;
            }
        }
        check(!foundCacheFile, "C77: system-like cache paths remain filtered by default");

        fs::remove_all(tmpDir);
    }

    {
        const auto root = fs::temp_directory_path() / ("me-scan-config-" + std::to_string(getpid()));
        fs::create_directories(root / "AppName.ApP" / "Contents");
        fs::create_directories(root / "not-excluded");
        fs::create_directories(root / "excluded");
        fs::create_directories(root / "excluded2");
        fs::create_directories(root / "blocked");
        std::ofstream(root / "AppName.ApP" / "Contents" / "exec") << "data";
        std::ofstream(root / "blocked" / "absent") << "blocked";
        std::ofstream(root / "excluded" / "absent") << "excluded";
        const std::vector<std::string> names = {
            "Pods", "Node_Modules", "a.TMP", ".Tmp", "file.download", "photo.*",
            "file.temp.txt", ".hidden", "版本.cache", "secretA", "r3.dat", "visible"
        };
        for (const auto& name : names) std::ofstream(root / name) << name;
        fs::create_hard_link(root / "visible", root / "linked");
        fs::create_directory_symlink(root / "blocked", root / "symlink");

        ScanConfig cfg;
        cfg.includeHidden = true;
        cfg.restrictToRootDevice = true;
        cfg.excludedPaths = {(root / "excluded").string()};
        cfg.hardExcludedPaths = {(root / "blocked").string() + "/"};
        cfg.excludedPatterns = {"node_modules", "pods", "*.tmp", "*.cache", "*.download",
                                "photo.\\*", "secret?", "r[0-9].dat"};
        std::set<std::string> expected{"AppName.ApP", "not-excluded", "excluded2", "linked", "symlink"};
        for (const auto& name : names) {
            bool filtered = false;
            for (const auto& pattern : cfg.excludedPatterns)
                filtered |= fnmatch(pattern.c_str(), name.c_str(), FNM_CASEFOLD) == 0;
            if (!filtered) expected.insert(name);
        }
        DirectoryScanner scanner;
        scanner.scan({root.string() + "/", root.string(), (root / "blocked").string()}, cfg);
        auto records = scanner.takeResults();
        std::set<std::string> actual;
        bool metadataOK = true;
        for (const auto& record : records) {
            struct stat st {};
            auto full = fs::path(record.path) / record.name;
            metadataOK &= lstat(full.c_str(), &st) == 0 && record.inode == st.st_ino &&
                record.devId == st.st_dev && record.modTime == st.st_mtime &&
                record.birthTime == st.st_birthtime &&
                record.size == (S_ISREG(st.st_mode) ? static_cast<uint64_t>(st.st_size) : 0);
            actual.insert(record.name);
        }
        check(metadataOK && records.size() == expected.size() && actual == expected,
              "C77: mixed rules match fnmatch, preserve metadata, hard links and path boundaries");
        check(scanner.getStats().symlinkCount.load() == 1 && scanner.getStats().dirCount.load() == 3,
              "C77: symbolic link not followed and explicit hard exclusion respected");
        cfg.excludedPatterns.clear();
        cfg.includeAppBundleContents = true;
        scanner.scan({root.string()}, cfg);
        records = scanner.takeResults();
        check(std::any_of(records.begin(), records.end(), [](const auto& row) { return row.name == "exec"; }) &&
              std::any_of(records.begin(), records.end(), [](const auto& row) { return row.name == "a.TMP"; }),
              "C77: reuse resets excluded patterns and honors app bundle traversal");
        fs::remove_all(root);
    }

    {
        const auto root = fs::temp_directory_path() / ("me-scan-wide-" + std::to_string(getpid()));
        constexpr unsigned width = 193; // three full 64-directory handoffs and a final partial batch
        std::set<std::string> expected;
        for (unsigned i = 0; i < width; ++i) {
            const auto child = root / ("dir-" + std::to_string(i));
            fs::create_directories(child / "nested");
            std::ofstream(child / "nested" / "file") << i;
            expected.insert(child.string());
            expected.insert((child / "nested").string());
            expected.insert((child / "nested" / "file").string());
        }
        DirectoryScanner scanner;
        ScanConfig cfg;
        for (unsigned workers : {1u, 4u, 8u, 16u}) {
            cfg.maxThreads = workers;
            scanner.scan({root.string(), (root / "dir-1").string(),
                          (root / "dir-1" / "nested").string(), (root / "missing").string()}, cfg);
            auto rows = scanner.takeResults();
            std::set<std::string> actual;
            for (const auto& row : rows) actual.insert((fs::path(row.path) / row.name).string());
            check(actual == expected && rows.size() == expected.size() &&
                  scanner.getStats().fileCount.load() == width &&
                  scanner.getStats().dirCount.load() == 2 * width,
                  "C77: directory handoffs retain every record and exact counters");
            check(scanner.failedPaths().size() == 1 &&
                  !scanner.wasPathScannedSuccessfully((root / "missing" / "child").string()) &&
                  scanner.wasPathScannedSuccessfully((root / "dir-0" / "nested").string()),
                  "C77: failed root remains protected while siblings succeed");
        }
        std::atomic<bool> cancelled{true};
        cfg.cancellationFlag = &cancelled;
        scanner.scan({root.string()}, cfg);
        check(scanner.isCancelled() && scanner.takeResults().empty() &&
              !scanner.wasPathScannedSuccessfully(root.string()), "C77: external cancellation protects root");
        cancelled = false;
        scanner.scan({root.string()}, cfg);
        check(scanner.takeResults().size() == expected.size() && scanner.failedPaths().empty(),
              "C77: no tasks or failures leaked from previous scans");
        fs::remove_all(root);
    }

    std::cout << "\n";
}
