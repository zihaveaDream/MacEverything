#pragma once
#include "MacEverything/Core/ContentSearch.h"
// Part 7: C1 — compactRecords + ContentIndex fileIndex remap

static void runCompactContentIndexTest() {
    std::cout << "═══ Part 7: CompactRecords + ContentIndex Remap ═══\n\n";

    // Create temp dir with test files
    std::string tmpDir = "/tmp/maceverything_c1_test_" + std::to_string(getpid());
    fs::create_directories(tmpDir);

    // Create test text files
    for (int i = 0; i < 5; i++) {
        std::string path = tmpDir + "/file" + std::to_string(i) + ".txt";
        std::ofstream ofs(path);
        ofs << "This is test file number " + std::to_string(i) + " with enough content to generate trigrams for indexing purposes.";
    }

    auto engine = std::make_shared<SearchEngine>();
    auto contentIndex = std::make_shared<ContentIndex>();
    contentIndex->setExtensions({"txt"});

    // Add records and index their content
    std::vector<uint32_t> indices;
    for (int i = 0; i < 5; i++) {
        FileRecord rec;
        rec.name = "file" + std::to_string(i) + ".txt";
        rec.path = tmpDir;
        rec.type = 1;
        rec.size = 100;
        rec.modTime = time(nullptr);
        uint32_t idx = engine->addRecord(std::move(rec));
        indices.push_back(idx);

        std::string fullPath = tmpDir + "/file" + std::to_string(i) + ".txt";
        contentIndex->indexFile(idx, fullPath);
    }

    check(contentIndex->indexedFileCount() == 5, "C1: All 5 files indexed in ContentIndex");

    // Remove files 1 and 3 to create tombstones
    engine->removeByPath(tmpDir + "/file1.txt");
    engine->removeByPath(tmpDir + "/file3.txt");
    contentIndex->removeFile(indices[1]);
    contentIndex->removeFile(indices[3]);

    check(engine->liveRecordCount() == 3, "C1: 3 live records after removal");
    check(contentIndex->indexedFileCount() == 3, "C1: 3 content-indexed files after removal");

    // Compact records (removes tombstones)
    engine->compactRecords();

    // Verify surviving files are still in SearchEngine
    for (int i : {0, 2, 4}) {
        std::string name = "file" + std::to_string(i) + ".txt";
        std::string fullPath = tmpDir + "/" + name;
        uint32_t newIdx = engine->indexForPath(fullPath);
        check(newIdx != UINT32_MAX, ("C1: file" + std::to_string(i) + " still in SearchEngine").c_str());
    }

    // Verify removed files are NOT in ContentIndex with old indices
    check(!contentIndex->isFileIndexed(indices[1]), "C1: file1 old index not in ContentIndex");
    check(!contentIndex->isFileIndexed(indices[3]), "C1: file3 old index not in ContentIndex");

    // Test via IndexPersistence.compact() integration
    std::string basePath = tmpDir + "/test_index.bin";
    std::string walPath = tmpDir + "/test_index.wal";
    auto persistence = std::make_unique<IndexPersistence>(engine, basePath, walPath, pagesPathFor(basePath), ptablePathFor(basePath), basePath + ".v6");
    persistence->attachWAL();

    // Add a new record, remove it, then compact via IndexPersistence
    FileRecord newRec;
    newRec.name = "extra.txt";
    newRec.path = tmpDir;
    newRec.type = 1;
    newRec.size = 50;
    newRec.modTime = time(nullptr);
    uint32_t extraIdx = engine->addRecord(std::move(newRec));
    engine->removeByPath(tmpDir + "/extra.txt");

    IndexMetadata meta;
    meta.lastEventId = 42;
    persistence->compact(meta, /*force=*/true);

    check(contentIndex->indexedFileCount() == 3, "C1: ContentIndex still has 3 files after IndexPersistence::compact()");

    persistence.reset();

    // Every real match is surrounded by a retired ID and a decoy with the
    // same bytes. Reusing an old candidate after compaction would expose the
    // decoy or silently lose a result. Use several snippet batches.
    {
        constexpr uint32_t count = 96;
        auto files = std::make_shared<SearchEngine>();
        auto contents = std::make_shared<ContentIndex>();
        contents->setExtensions({"txt"});
        std::vector<FileRecord> rows;
        std::vector<std::string> expected;
        for (uint32_t i = 0; i < count; ++i) {
            const auto suffix = std::to_string(i) + ".txt";
            rows.push_back({"retire-" + suffix, tmpDir, 1, 0, 1});
            for (const auto& prefix : {"visible-", "decoy-"}) {
                const auto name = prefix + suffix;
                std::ofstream(tmpDir + "/" + name) << "same needle";
                rows.push_back({name, tmpDir, 1, 11, 1});
            }
            expected.push_back("visible-" + suffix);
        }
        files->loadRecords(std::move(rows));
        const auto base = tmpDir + "/paired";
        IndexPersistence paired(files, base + ".bin", base + ".wal",
                                base + ".pages", base + ".ptable", base + ".v6");
        paired.setContentIndex(contents);
        paired.attachWAL();
        bool prepared = true;
        for (uint32_t i = 0; i < count; ++i) {
            prepared &= contents->indexFile(3 * i + 1, tmpDir + "/" + expected[i]);
            prepared &= files->removeByPath(tmpDir + "/retire-" + std::to_string(i) + ".txt");
        }
        check(prepared, "C1: create shifted content candidate IDs");
        auto verify = [&] {
            const auto hits = searchFileContents(*files, *contents, "needle", 0);
            if (hits.size() != expected.size()) return false;
            for (size_t i = 0; i < hits.size(); ++i)
                if (hits[i].fileName != expected[i] || hits[i].matchOffset != 5) return false;
            return true;
        };
        check(verify(), "C1: pre-compaction content candidates retain identity and offset");
        std::atomic<bool> started{false}, stop{false};
        bool valid = true;
        std::thread query([&] {
            started = true;
            do { valid &= verify(); } while (!stop.load());
        });
        while (!started.load()) std::this_thread::yield();
        paired.fullCompact(meta);
        stop = true;
        query.join();
        check(valid && verify() && files->recordCount() == 2 * count,
              "C1: content queries survive concurrent compaction without reading decoys");
        for (const auto& row : files->exportRecords())
            files->removeByPath(SearchEngine::makeFullPath(row.path, row.name));
        paired.fullCompact(meta);
        check(contents->indexedFileCount() == 0 && contents->queryCandidates("needle").empty(),
              "C1: retiring all IDs also clears the content map");
    }
    fs::remove_all(tmpDir);
    std::cout << "\n";
}
