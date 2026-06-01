#pragma once
// ═══════════════════════════════════════════════════════
//  Part 78: batchRescanPrefix data-loss guard (P0 regression)
//
//  Reproduces the P0 bug where an FSEvents-triggered subtree rescan of the
//  filesystem root "/" (or an empty/degenerate prefix) tombstoned every record
//  in the index. A permission-limited rescan of "/" then replaced ~300K records
//  with ~1K, destroying the index.
//
//  These tests construct a populated SearchEngine and assert that an unsafe
//  prefix ("/", "", "//") does NOT wipe the index.
// ═══════════════════════════════════════════════════════

static void runRescanDataLossTests() {
    std::cout << "========================================\n";
    std::cout << "  Part 78: batchRescanPrefix data-loss guard\n";
    std::cout << "========================================\n\n";

    auto buildPopulatedEngine = [](SearchEngine& engine) {
        std::vector<FileRecord> initial;
        for (uint32_t i = 0; i < 200; i++) {
            initial.push_back({"users_file_" + std::to_string(i) + ".txt", "/Users/me", 1,
                                static_cast<uint64_t>(i), static_cast<time_t>(1000 + i)});
        }
        for (uint32_t i = 0; i < 100; i++) {
            initial.push_back({"apps_file_" + std::to_string(i) + ".app", "/Applications", 2,
                                static_cast<uint64_t>(i), static_cast<time_t>(2000 + i)});
        }
        engine.loadRecords(std::move(initial));
    };

    // ── Test 1: root prefix "/" must not wipe the index ──
    std::cout << "  --- Root prefix \"/\" ---\n";
    {
        SearchEngine engine;
        buildPopulatedEngine(engine);
        check(engine.liveRecordCount() == 300, "initial: liveRecordCount == 300");

        // Simulate a permission-limited rescan of "/" returning very few records.
        std::vector<FileRecord> sparse;
        sparse.push_back({"only_visible.txt", "/", 1, 0, 9999});

        uint32_t removed = engine.batchRescanPrefix("/", std::move(sparse));

        check(removed == 0, "root \"/\" rescan removed 0 records (refused)");
        check(engine.liveRecordCount() == 300, "root \"/\" rescan left index intact (300)");

        auto res = engine.query("users_file_0");
        check(res.size() == 1, "existing record still present after \"/\" rescan");
        res = engine.query("only_visible");
        check(res.empty(), "sparse rescan record was NOT inserted (whole op refused)");
    }

    // ── Test 2: empty prefix must not wipe the index ──
    std::cout << "\n  --- Empty prefix \"\" ---\n";
    {
        SearchEngine engine;
        buildPopulatedEngine(engine);

        std::vector<FileRecord> empty;
        uint32_t removed = engine.batchRescanPrefix("", std::move(empty));

        check(removed == 0, "empty prefix rescan removed 0 records (refused)");
        check(engine.liveRecordCount() == 300, "empty prefix rescan left index intact (300)");
    }

    // ── Test 3: degenerate all-slash prefix "//" must not wipe the index ──
    std::cout << "\n  --- Degenerate prefix \"//\" ---\n";
    {
        SearchEngine engine;
        buildPopulatedEngine(engine);

        std::vector<FileRecord> sparse;
        sparse.push_back({"junk.txt", "//", 1, 0, 1});
        uint32_t removed = engine.batchRescanPrefix("//", std::move(sparse));

        check(removed == 0, "\"//\" prefix rescan removed 0 records (refused)");
        check(engine.liveRecordCount() == 300, "\"//\" prefix rescan left index intact (300)");
    }

    // ── Test 4: relative (non-absolute) prefix must be refused ──
    std::cout << "\n  --- Non-absolute prefix ---\n";
    {
        SearchEngine engine;
        buildPopulatedEngine(engine);

        std::vector<FileRecord> sparse;
        sparse.push_back({"x.txt", "Users/me", 1, 0, 1});
        uint32_t removed = engine.batchRescanPrefix("Users/me", std::move(sparse));

        check(removed == 0, "non-absolute prefix rescan removed 0 records (refused)");
        check(engine.liveRecordCount() == 300, "non-absolute prefix left index intact (300)");
    }

    // ── Test 5: legitimate subtree rescan still works (no regression) ──
    std::cout << "\n  --- Legitimate subtree still works ---\n";
    {
        SearchEngine engine;
        buildPopulatedEngine(engine);

        std::vector<FileRecord> fresh;
        for (uint32_t i = 0; i < 5; i++) {
            fresh.push_back({"fresh_" + std::to_string(i) + ".txt", "/Users/me", 1,
                              static_cast<uint64_t>(i), static_cast<time_t>(7000 + i)});
        }
        uint32_t removed = engine.batchRescanPrefix("/Users/me", std::move(fresh));

        check(removed == 200, "legit subtree rescan removed the 200 /Users/me records");
        check(engine.liveRecordCount() == 105, "legit rescan: 100 (/Applications) + 5 fresh = 105");

        auto res = engine.query("fresh_0");
        check(res.size() == 1, "legit rescan inserted fresh records");
        res = engine.query("apps_file_0");
        check(res.size() == 1, "legit rescan left sibling subtree (/Applications) intact");
    }

    std::cout << "\n";
}
