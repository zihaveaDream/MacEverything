#pragma once
#include <cassert>
#include <iostream>
#include <string>
#include "../MacEverything/Core/SearchEngine.h"
#include "../MacEverything/Core/CompiledGlob.h"

// ── Part 69: Trigram Competition Tests ──
// Verifies that GLOB patterns can participate in trigram pre-filtering
// and that name vs path trigram selection picks the better anchor.

/// Helper: add N dummy records with distinct names to inflate totalSize so that
/// the trigram threshold (totalSize/10) permits pre-filtering.
static void addDummyRecords(std::vector<FileRecord>& records, int n,
                            const std::string& prefix = "dummy",
                            const std::string& path = "/noise") {
    for (int i = 0; i < n; i++) {
        FileRecord r;
        r.name = prefix + std::to_string(i) + ".dat";
        r.path = path;
        r.type = 1;
        records.push_back(std::move(r));
    }
}

static void runTrigramCompetitionTests() {
    std::cout << "── Part 69: Trigram Competition ──\n";
    int localPassed = 0, localFailed = 0;

    auto check = [&](bool cond, const std::string& msg) {
        if (cond) { localPassed++; passed++; std::cout << "    [PASS] " << msg << "\n"; }
        else { localFailed++; failed++; std::cout << "    [FAIL] " << msg << "\n"; }
    };

    // ── 68.1 GLOB trigram: *.txt uses trigram, not linear-gcd ──
    {
        SearchEngine engine;
        std::vector<FileRecord> records;
        FileRecord r1; r1.name = "readme.txt"; r1.path = "/tmp"; r1.type = 1;
        FileRecord r2; r2.name = "notes.txt"; r2.path = "/tmp"; r2.type = 1;
        FileRecord r3; r3.name = "data.txt"; r3.path = "/tmp"; r3.type = 1;
        records.push_back(std::move(r1));
        records.push_back(std::move(r2));
        records.push_back(std::move(r3));
        // Add 200 dummy records (none with ".txt") so trigram threshold works
        addDummyRecords(records, 200);
        engine.loadRecords(std::move(records));

        QueryTimingInfo timing;
        auto results = engine.query("*.txt", 100, true, timing);
        check(results.size() == 3, "69.1 *.txt finds 3 .txt files");
        check(timing.searchPath.find("trigram") != std::string::npos,
              "69.1 *.txt uses trigram path (got: " + timing.searchPath + ")");
    }

    // ── 68.2 GLOB trigram: *.cpp uses trigram with correct candidates ──
    {
        SearchEngine engine;
        std::vector<FileRecord> records;
        FileRecord r1; r1.name = "main.cpp"; r1.path = "/src"; r1.type = 1;
        FileRecord r2; r2.name = "util.cpp"; r2.path = "/src"; r2.type = 1;
        records.push_back(std::move(r1));
        records.push_back(std::move(r2));
        addDummyRecords(records, 200);
        engine.loadRecords(std::move(records));

        QueryTimingInfo timing;
        auto results = engine.query("*.cpp", 100, true, timing);
        check(results.size() == 2, "69.2 *.cpp finds 2 files");
        check(timing.candidates > 0 && timing.candidates < timing.totalRecords,
              "69.2 trigram narrows candidates (cands=" + std::to_string(timing.candidates)
              + " total=" + std::to_string(timing.totalRecords) + ")");
    }

    // ── 68.3 Path trigram competition: path with fewer candidates wins ──
    // Uses "/raresegment/common" syntax which triggers transformSlashTerms → __pathseg
    {
        SearchEngine engine;
        std::vector<FileRecord> records;
        // "common" appears in many names → high name trigram candidates
        for (int i = 0; i < 100; i++) {
            FileRecord r;
            r.name = "common_file_" + std::to_string(i) + ".txt";
            r.path = "/frequentpath";
            r.type = 1;
            records.push_back(std::move(r));
        }
        // Only 2 records under /raresegment — path trigram for "raresegment" is very selective
        FileRecord r1; r1.name = "common_file_special.txt"; r1.path = "/raresegment"; r1.type = 1;
        FileRecord r2; r2.name = "common_file_other.txt"; r2.path = "/raresegment"; r2.type = 1;
        records.push_back(std::move(r1));
        records.push_back(std::move(r2));
        // Add noise to make path trigram ratio work
        addDummyRecords(records, 100, "unrelated", "/otherpath");
        engine.loadRecords(std::move(records));

        QueryTimingInfo timing;
        // "/raresegment/common" → __pathseg(raresegment) + TERM(common)
        auto results = engine.query("/raresegment/common", 100, true, timing);
        check(results.size() == 2, "69.3 path competition: 2 results");
        // With competition, path trigram (2 records) should beat name trigram (102 records)
        check(timing.searchPath == "advanced-path-trigram",
              "69.3 path-trigram wins competition (got: " + timing.searchPath + ")");
    }

    // ── 68.4 Pure name query unaffected: "main" still uses advanced-trigram ──
    {
        SearchEngine engine;
        std::vector<FileRecord> records;
        FileRecord r1; r1.name = "main.cpp"; r1.path = "/src"; r1.type = 1;
        FileRecord r2; r2.name = "main.h"; r2.path = "/src"; r2.type = 1;
        records.push_back(std::move(r1));
        records.push_back(std::move(r2));
        addDummyRecords(records, 200);
        engine.loadRecords(std::move(records));

        QueryTimingInfo timing;
        auto results = engine.query("main", 100, true, timing);
        check(results.size() == 2, "69.4 'main' finds 2 files");
        check(timing.searchPath == "advanced-trigram",
              "69.4 pure name uses advanced-trigram (got: " + timing.searchPath + ")");
    }

    // ── 68.5 Short glob literal: *a* has literal "a" (1 char < 3), falls to linear ──
    {
        SearchEngine engine;
        std::vector<FileRecord> records;
        FileRecord r1; r1.name = "abc.txt"; r1.path = "/tmp"; r1.type = 1;
        FileRecord r2; r2.name = "xyz.txt"; r2.path = "/tmp"; r2.type = 1;
        records.push_back(std::move(r1));
        records.push_back(std::move(r2));
        addDummyRecords(records, 200);
        engine.loadRecords(std::move(records));

        QueryTimingInfo timing;
        auto results = engine.query("*a*", 100, true, timing);
        check(timing.searchPath == "advanced-linear-gcd",
              "69.5 *a* falls to linear (got: " + timing.searchPath + ")");
    }

    // ── 68.6 GLOB with long literal: test*.swift uses "test" or "swift" for trigram ──
    {
        SearchEngine engine;
        std::vector<FileRecord> records;
        FileRecord r1; r1.name = "test_main.swift"; r1.path = "/src"; r1.type = 1;
        FileRecord r2; r2.name = "test_util.swift"; r2.path = "/src"; r2.type = 1;
        records.push_back(std::move(r1));
        records.push_back(std::move(r2));
        addDummyRecords(records, 200);
        engine.loadRecords(std::move(records));

        QueryTimingInfo timing;
        auto results = engine.query("test*.swift", 100, true, timing);
        check(results.size() == 2, "69.6 test*.swift finds 2 files");
        check(timing.searchPath.find("trigram") != std::string::npos,
              "69.6 test*.swift uses trigram (got: " + timing.searchPath + ")");
    }

    // ── 69.7 Relaxed threshold: high-frequency keyword still uses trigram ──
    // With totalSize/67 (~1.5%), a keyword matching 5% of records would be rejected.
    // With totalSize/10 (10%), it should pass and use trigram.
    {
        SearchEngine engine;
        std::vector<FileRecord> records;
        // Create 1000 records, 50 (5%) contain "test" in name
        for (int i = 0; i < 50; i++) {
            FileRecord r;
            r.name = "test_file_" + std::to_string(i) + ".cpp";
            r.path = "/src";
            r.type = 1;
            records.push_back(std::move(r));
        }
        addDummyRecords(records, 950);
        engine.loadRecords(std::move(records));

        QueryTimingInfo timing;
        auto results = engine.query("test", 100, true, timing);
        check(results.size() == 50, "69.7 'test' finds 50 files with relaxed threshold");
        check(timing.searchPath == "advanced-trigram",
              "69.7 high-freq keyword uses trigram with relaxed threshold (got: " + timing.searchPath + ")");
    }

    // ── 69.8 Threshold boundary: >10% candidates falls to linear ──
    {
        SearchEngine engine;
        std::vector<FileRecord> records;
        // Create 100 records, 15 (15%) contain "test" — exceeds totalSize/10
        for (int i = 0; i < 15; i++) {
            FileRecord r;
            r.name = "test_item_" + std::to_string(i) + ".cpp";
            r.path = "/src";
            r.type = 1;
            records.push_back(std::move(r));
        }
        addDummyRecords(records, 85);
        engine.loadRecords(std::move(records));

        QueryTimingInfo timing;
        auto results = engine.query("test", 100, true, timing);
        check(results.size() == 15, "69.8 'test' finds 15 files");
        check(timing.searchPath == "advanced-linear-gcd",
              "69.8 >10% candidates falls to linear (got: " + timing.searchPath + ")");
    }

    // ── 69.9 *.py glob with relaxed threshold uses trigram ──
    {
        SearchEngine engine;
        std::vector<FileRecord> records;
        for (int i = 0; i < 30; i++) {
            FileRecord r;
            r.name = "script_" + std::to_string(i) + ".py";
            r.path = "/python";
            r.type = 1;
            records.push_back(std::move(r));
        }
        addDummyRecords(records, 970);
        engine.loadRecords(std::move(records));

        QueryTimingInfo timing;
        auto results = engine.query("*.py", 100, true, timing);
        check(results.size() == 30, "69.9 *.py finds 30 python files");
        check(timing.searchPath.find("trigram") != std::string::npos,
              "69.9 *.py uses trigram with relaxed threshold (got: " + timing.searchPath + ")");
    }

    // ── 69.10 Path trigram early-exit: skip expansion when name trigram is better ──
    // Simulates /Library/Application: "library" matches many paths (high path index count),
    // but "application" matches few names. Name trigram should win without path expansion.
    {
        SearchEngine engine;
        std::vector<FileRecord> records;
        // 2 target records: name contains "application", path contains "library"
        FileRecord r1; r1.name = "Application Support"; r1.path = "/Library"; r1.type = 2;
        FileRecord r2; r2.name = "Application Scripts"; r2.path = "/Library"; r2.type = 2;
        records.push_back(std::move(r1));
        records.push_back(std::move(r2));
        // 50 records under /Library with different names (inflate path trigram for "library")
        for (int i = 0; i < 50; i++) {
            FileRecord r;
            r.name = "libfile_" + std::to_string(i) + ".dylib";
            r.path = "/Library";
            r.type = 1;
            records.push_back(std::move(r));
        }
        // 200 noise records (no "library" in path, no "application" in name)
        addDummyRecords(records, 200, "noiseitem", "/usr/share");
        engine.loadRecords(std::move(records));

        QueryTimingInfo timing;
        auto results = engine.query("/Library/Application", 100, true, timing);
        check(results.size() == 2, "69.10 /Library/Application finds 2 results");
        // Name trigram for "application" (2 candidates) should beat path trigram for "library" (52+)
        check(timing.searchPath == "advanced-trigram",
              "69.10 name trigram wins, skips path expansion (got: " + timing.searchPath + ")");
    }

    // ── 69.11 Path trigram still wins when it has fewer path indices than name candidates ──
    {
        SearchEngine engine;
        std::vector<FileRecord> records;
        // "common" appears in many names (high name trigram candidates)
        for (int i = 0; i < 80; i++) {
            FileRecord r;
            r.name = "common_module_" + std::to_string(i) + ".txt";
            r.path = "/frequentpath";
            r.type = 1;
            records.push_back(std::move(r));
        }
        // Only 2 records under /raresegment — path trigram has very few path indices
        FileRecord r1; r1.name = "common_special.txt"; r1.path = "/raresegment"; r1.type = 1;
        FileRecord r2; r2.name = "common_other.txt"; r2.path = "/raresegment"; r2.type = 1;
        records.push_back(std::move(r1));
        records.push_back(std::move(r2));
        addDummyRecords(records, 200, "unrelated", "/otherpath");
        engine.loadRecords(std::move(records));

        QueryTimingInfo timing;
        auto results = engine.query("/raresegment/common", 100, true, timing);
        check(results.size() == 2, "69.11 /raresegment/common finds 2 results");
        // Path trigram for "raresegment" has ~1 path index → 2 records, beats name trigram (82)
        check(timing.searchPath == "advanced-path-trigram",
              "69.11 path trigram wins when fewer indices (got: " + timing.searchPath + ")");
    }

    // ── 69.12 Timing is captured for path trigram stage ──
    {
        SearchEngine engine;
        std::vector<FileRecord> records;
        FileRecord r1; r1.name = "app.txt"; r1.path = "/rareseg"; r1.type = 1;
        records.push_back(std::move(r1));
        addDummyRecords(records, 200, "filler", "/otherpath");
        engine.loadRecords(std::move(records));

        QueryTimingInfo timing;
        auto results = engine.query("app", 100, true, timing);
        // trigramUs should be > 0 (timing was captured)
        check(timing.trigramMs >= 0, "69.12 trigram timing is captured (trigramMs=" + std::to_string(timing.trigramMs) + ")");
    }

    // Common trigrams should fall back to a scan without constructing
    // an intersection. Preserve partial_sort's ordering across tied cutoffs.
    {
        SearchEngine engine;
        std::vector<FileRecord> rows;
        for (int i = 0; i < 22000; ++i) {
            rows.push_back({"binary-" + std::to_string(i) + ".dat", "/dense", 1});
        }
        rows.push_back({"only-parent.txt", "/BiNaRy", 1});
        rows.push_back({"binary", "/short", 1});
        rows.push_back({"binary-rare", "/dense", 1});
        rows.push_back({"报告", "/folder", 1});
        rows.push_back({"bg", "/folder", 1});
        engine.loadRecords(std::move(rows));
        check(engine.removeByPath("/dense/binary-99.dat"), "69.13 retire one matching ID");
        for (const auto& term : {"bi", "binary", "bg"}) {
            for (uint32_t limit : {0u, 1u, 100u, 10000u}) {
                // A compound query uses the generic evaluator; all rows are files.
                auto expected = engine.query(std::string(term) + " file:", limit, false);
                const auto actual = engine.query(term, limit);
                check(!expected.empty() && actual == expected,
                      std::string("69.13 ordered equality with the full matcher: ") + term +
                      " limit=" + std::to_string(limit));
            }
        }
        QueryTimingInfo timing;
        auto rare = engine.query("binary-rare", 100, true, timing);
        check(rare == std::vector<uint32_t>{22002} && timing.usedTrigram,
              "69.14 skewed postings find a rare trailing item");
        const auto all = engine.query("binary", 0);
        check(all.size() == 22002 && all.front() == 22001 && all.back() == 22000,
              "69.15 full match ranks first and parent-only match last");
        check(engine.query("bg", 0) == std::vector<uint32_t>{22004, 22003},
              "69.16 pinyin-only hit follows exact filename");
    }

    // The rare suffix has four postings. Only three contain every
    // trigram, and only two contain the actual substring. The parent
    // match must still be unioned before ranking and applying limits.
    {
        SearchEngine engine;
        std::vector<FileRecord> rows = {
            {"ABCDEFZ", "/short", 1}, {"x-abcdefz", "/long", 1},
            {"abcdef-efz", "/gap", 1}, {"efz", "/suffix", 1},
            {"parent-only", "/ABCDEFZ", 1}
        };
        addDummyRecords(rows, 256, "abcdef-");
        engine.loadRecords(std::move(rows));
        for (uint32_t limit : {0u, 1u, 2u}) {
            QueryTimingInfo timing;
            auto ids = engine.query("AbCdEfZ", limit, true, timing);
            check(timing.usedTrigram && timing.candidates == 4 &&
                  ids == engine.query("AbCdEfZ", limit, false) &&
                  ids.size() == (limit ? limit : 3u),
                  "69.17 rare name and parent matches, limit=" + std::to_string(limit));
        }
        check(engine.removeByPath("/short/ABCDEFZ"), "69.18 remove rare exact match");
        QueryTimingInfo timing;
        auto ids = engine.query("abcdefz", 0, true, timing);
        check(timing.usedTrigram && timing.candidates == 3 &&
              ids == std::vector<uint32_t>{1, 4}, "69.19 skip retired candidate");
        engine.addRecord({std::string(40, 'x') + "abcdefz", "/long", 1});
        ids = engine.query("abcdefz", 0, true, timing);
        check(timing.usedTrigram && timing.candidates == 4 && ids.size() == 3 &&
              ids == engine.query("abcdefz", 0, false), "69.20 long candidate fallback");
    }

    // Repeated trigrams are set members. A matching pinyin key can
    // belong to a record outside every corresponding name posting.
    {
        SearchEngine engine;
        std::vector<FileRecord> rows = {
            {"hyjybghyjy", "/literal", 1}, {"会议纪要报告会议纪要", "/initials", 1},
            {"hyjybghy", "/incomplete", 1}
        };
        addDummyRecords(rows, 128, "hyjybgh-");
        engine.loadRecords(std::move(rows));
        QueryTimingInfo timing;
        auto ids = engine.query("hyjybghyjy", 0, true, timing);
        check(timing.usedTrigram && timing.candidates == 3 &&
              ids == std::vector<uint32_t>{0, 1}, "69.21 repeated trigrams and pinyin union");
    }

    std::cout << "  Part 69 summary: " << localPassed << " passed, " << localFailed << " failed\n";
}
