#pragma once
#include "../MacEverything/Core/ContentSearch.h"
#include "test_mandarin_initials.h"

static void runSearchRegressionTests() {
    runMandarinInitialsTests();
    SearchEngine engine;
    std::vector<FileRecord> records;
    auto add = [&](const char* name, uint8_t type, uint64_t size, time_t date) {
        FileRecord record;
        record.name = name; record.path = "/My Documents";
        record.type = type; record.size = size; record.modTime = date;
        records.push_back(record);
    };
    add("alpha.txt", 1, 1536, 1709164800); // 2024-02-29 UTC
    add("alpha-folder", 2, 0, 1709164800);
    add("Beta.txt", 1, 0, -86400); // before the Unix epoch
    engine.loadRecords(std::move(records));
    std::weak_ptr<std::atomic<uint64_t>> retired;
    {
        auto [token, expected] = engine.acquireSessionGeneration(765);
        retired = token;
        engine.cancelSession(765);
        CHECK(token->load() != expected);
    }
    CHECK(retired.expired());
    {
        auto token = databaseQueryGeneration(765);
        retired = token;
        const auto expected = token->load();
        cancelDatabaseQuery(765);
        CHECK(token->load() != expected);
    }
    CHECK(retired.expired());
    for (bool trigram : {true, false}) {
        for (const char* query : {"size:.", "size:18446744073709551616", "dm:>unknown", "dm:2023-02-29"}) {
            CHECK(engine.query(query, 100, trigram).empty());
        }
        CHECK(engine.query("<alpha | Beta> type:file", 100, trigram).size() == 2);
        CHECK(engine.query("<regex:\"alpha|Beta\"> type:file", 100, trigram).size() == 2);
        CHECK(engine.query("case:regex:\"^Beta\"", 100, trigram).size() == 1);
        CHECK(engine.query("case:regex:\"^beta\"", 100, trigram).empty());
        CHECK(engine.query("case:wfn:\"Beta.txt\"", 100, trigram).size() == 1);
        CHECK(engine.query("case:wfn:\"beta.txt\"", 100, trigram).empty());
        CHECK(engine.query("case:ww:\"Beta\"", 100, trigram).size() == 1);
        CHECK(engine.query("case:ww:\"beta\"", 100, trigram).empty());
        CHECK(engine.query("case:\"*Beta*\"", 100, trigram).size() == 1);
        CHECK(engine.query("case:\"*beta*\"", 100, trigram).empty());
        CHECK(engine.query("case:<alpha | Beta> ext:txt", 100, trigram).size() == 2);
        CHECK(engine.query("case:<alpha | beta> ext:txt", 100, trigram).size() == 1);
        CHECK(engine.query("case:<Beta txt ext:txt>", 100, trigram).size() == 1);
        CHECK(engine.query("case:<Beta TXT ext:txt>", 100, trigram).empty());
        CHECK(engine.query("case:<ww:<Beta ext:txt>>", 100, trigram).size() == 1);
        CHECK(engine.query("case:<ww:<Bet ext:txt>>", 100, trigram).empty());
        CHECK(engine.query("wfn:<\"Beta.txt\" ext:txt>", 100, trigram).size() == 1);
        CHECK(engine.query("wfn:<\"Beta.txt\" ext:cpp>", 100, trigram).empty());
        CHECK(engine.query("case:regex:alpha|Beta", 100, trigram).size() == 3);
        CHECK(engine.query("case:regex:alpha|beta", 100, trigram).size() == 2);
        CHECK(engine.query("path:\"/My Documents\" type:file", 100, trigram).size() == 2);
        CHECK(engine.query("size:1.5kb", 100, trigram).size() == 1);
        CHECK(engine.query("dm:<1970", 100, trigram).size() == 1);
    }
}

static std::string regressionHttpRequest(uint16_t port, const std::string& request) {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return {};
    timeval timeout{2, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    sockaddr_in address{};
    address.sin_family = AF_INET; address.sin_port = htons(port);
    address.sin_addr.s_addr = inet_addr("127.0.0.1");
    if (::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) { ::close(fd); return {}; }
    size_t sent = 0;
    while (sent < request.size()) {
        auto count = ::send(fd, request.data() + sent, request.size() - sent, 0);
        if (count <= 0) { ::close(fd); return {}; }
        sent += static_cast<size_t>(count);
    }
    ::shutdown(fd, SHUT_WR);
    std::string response;
    char bytes[4096];
    while (auto count = ::recv(fd, bytes, sizeof(bytes), 0)) {
        if (count < 0) break;
        response.append(bytes, static_cast<size_t>(count));
    }
    ::close(fd);
    return response;
}

static void runHttpLifecycleRegressionTests() {
    HttpServer server;
    std::atomic<int> rebuilds{0};
    HttpServer::AdminCallbacks callbacks;
    callbacks.onRebuildIndex = [&] { ++rebuilds; };
    server.setAdminCallbacks(std::move(callbacks));
    auto engine = std::make_shared<SearchEngine>();
    const bool started = server.start(0, [engine] { return engine; }, [] { return std::shared_ptr<ContentIndex>{}; });
    CHECK(started && server.port() != 0);
    if (!started || !server.port()) return;
    auto incomplete = regressionHttpRequest(server.port(), "POST /api/index/rebuild HTTP/1.1\r\nContent-Length: 7\r\n\r\n{}");
    CHECK(incomplete.find("408") != std::string::npos && rebuilds == 0);
    auto invalid = regressionHttpRequest(server.port(), "POST /api/index/rebuild HTTP/1.1\r\nContent-Length: -1\r\n\r\n");
    CHECK(invalid.find("400") != std::string::npos && rebuilds == 0);
    auto valid = regressionHttpRequest(server.port(), "POST /api/index/rebuild HTTP/1.1\r\ncOnTeNt-LeNgTh: 2\r\n\r\n{}");
    CHECK(valid.find("202") != std::string::npos && rebuilds == 1);
    bool healthy = true;
    for (int request = 0; request < 200; ++request) {
        healthy &= regressionHttpRequest(server.port(), "GET /api/health HTTP/1.1\r\n\r\n").find("200") != std::string::npos;
    }
    CHECK(healthy);
    const auto start = std::chrono::steady_clock::now();
    server.stop();
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(2));
    CHECK(!server.isRunning());
}

static void runContentScopeRegressionTests() {
    char pattern[] = "/tmp/me-content-scope-XXXXXX";
    const char* temporary = mkdtemp(pattern);
    CHECK(temporary != nullptr);
    if (!temporary) return;
    const std::filesystem::path root(temporary);
    struct Cleanup { std::filesystem::path root; ~Cleanup() { std::filesystem::remove_all(root); } } cleanup{root};
    std::filesystem::create_directory(root / "inside");
    const std::vector<std::pair<std::filesystem::path, std::string>> files = {
        {root / "outside.txt", "abcd"},
        {root / "inside" / "false-positive.txt", "abc bcd"},
        {root / "inside" / "match.txt", "prefix abcd suffix"}
    };
    auto engine = std::make_shared<SearchEngine>();
    auto content = std::make_shared<ContentIndex>();
    content->setExtensions({"txt"});
    std::vector<FileRecord> records;
    for (const auto& [path, text] : files) {
        std::ofstream(path) << text;
        FileRecord record{};
        record.name = path.filename().string(); record.path = path.parent_path().string();
        record.type = 1; record.size = text.size();
        records.push_back(record);
    }
    engine->loadRecords(std::move(records));
    for (uint32_t i = 0; i < files.size(); ++i) CHECK(content->indexFile(i, files[i].first.string()));
    CHECK(content->queryCandidates("abcd").size() == 3); // includes a trigram false positive
    auto scoped = searchFileContents(*engine, *content, "abcd", 1, {(root / "inside").string()});
    CHECK(scoped.size() == 1 && scoped[0].fileName == "match.txt");
    auto excluded = searchFileContents(*engine, *content, "abcd", 1, {"/"}, {files[0].first.string()});
    CHECK(excluded.size() == 1 && excluded[0].fileName == "match.txt");
    CHECK(!contentPathInScope("/data-two/file", {"/data"}, {}));
    CHECK(contentPathInScope("/data/file", {"/"}, {}));
    CHECK(!contentPathInScope("/data/file", {}, {"/"}));
    std::filesystem::remove(files[0].first);
    HttpServer server;
    const bool started = server.start(0, [engine] { return engine; }, [content] { return content; });
    CHECK(started);
    if (started) {
        auto response = regressionHttpRequest(server.port(), "GET /api/search/content?q=abcd&limit=1 HTTP/1.1\r\n\r\n");
        CHECK(response.find("match.txt") != std::string::npos);
        CHECK(response.find("prefix abcd suffix") != std::string::npos);
        CHECK(response.find("\"count\":1") != std::string::npos);
        CHECK(response.find("false-positive.txt") == std::string::npos);
        server.stop();
    }
}
