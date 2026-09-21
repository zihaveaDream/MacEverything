#pragma once
#include "../MacEverything/Core/DatabaseQuery.h"
#include "../MacEverything/Core/HttpServer.h"
#include <algorithm>
#include <iostream>
#include <set>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>

static std::string databaseTestHttpGet(uint16_t port, const std::string& path) {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return {};
    timeval timeout{2, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = inet_addr("127.0.0.1");
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return {};
    }
    const std::string request = "GET " + path + " HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
    if (::send(fd, request.data(), request.size(), 0) < 0) {
        ::close(fd);
        return {};
    }
    std::string response;
    char buffer[4096];
    ssize_t count;
    while ((count = ::recv(fd, buffer, sizeof(buffer), 0)) > 0)
        response.append(buffer, static_cast<size_t>(count));
    ::close(fd);
    return response;
}

static void runDatabaseQueryTests() {
    std::cout << "\n=== Persistent database query and HTTP scope tests ===\n";
    auto local = std::make_shared<SearchEngine>();
    std::vector<FileRecord> localRecords;
    for (int i = 0; i < 6; ++i)
        localRecords.push_back({"common_local_" + std::to_string(i) + ".txt", "/Users/test", 1, 10, 100 + i});
    localRecords.push_back({"shared.txt", "/Users/test", 1, 10, 700});
    localRecords.push_back({"local_only.txt", "/Users/test", 1, 10, 800});
    local->loadRecords(std::move(localRecords));
    auto diskA = std::make_shared<SearchEngine>();
    diskA->loadRecords({{"common_external.txt", "/Volumes/Same", 1, 20, 1000},
                        {"shared.txt", "/Volumes/Same", 1, 20, 900}});
    auto diskB = std::make_shared<SearchEngine>();
    diskB->loadRecords({{"common_backup.txt", "/Volumes/Same", 1, 30, 1100},
                        {"shared.txt", "/Volumes/Same", 1, 30, 1200}});
    std::vector<IndexDatabaseSource> sources = {
        {"local", "This Mac", "/", true, false, local},
        {"disk-a", "Photos \"A\"", "/Volumes/Same", false, false, diskA},
        {"disk-b", "Backup", "/Volumes/Same", true, false, diskB}
    };

    auto all = queryIndexDatabases(sources, "common", 100);
    check(all.size() == 8, "all databases contribute filename matches, including offline disks");
    check(queryIndexDatabases(sources, "common", 0).size() == 8,
          "unlimited filename search returns every database match");
    auto limited = queryIndexDatabases(sources, "common", 3);
    std::set<std::string> limitedIDs;
    for (const auto& result : limited) limitedIDs.insert(result.databaseID);
    check(limited.size() == 3 && limitedIDs.size() == 3,
          "global result limit fairly includes later disks when local results alone fill it");
    auto scoped = queryIndexDatabases({sources[1]}, "common", 100);
    check(scoped.size() == 1 && scoped.front().databaseID == "disk-a" && !scoped.front().online,
          "selecting an offline database returns only its saved filename records");
    auto shared = queryIndexDatabases(sources, "shared.txt", 100);
    check(shared.size() == 3, "same filename across disks remains distinct");
    size_t sharedVolumePaths = 0;
    std::set<std::string> sharedIDs;
    for (const auto& result : shared) {
        if (result.record.path == "/Volumes/Same") {
            ++sharedVolumePaths;
            sharedIDs.insert(result.databaseID);
        }
    }
    check(sharedVolumePaths == 2 && sharedIDs.size() == 2,
          "identical mount path and filename retain different disk identities");
    auto recent = queryIndexDatabases(sources, "", 3, 0, true);
    check(recent.size() == 3 && recent[0].record.modTime == 1200 &&
          recent[1].record.modTime == 1100 && recent[2].record.modTime == 1000,
          "recent files use global modification ordering before truncation");
    auto sessionResults = queryIndexDatabases(sources, "common", 3, 77);
    check(sessionResults.size() == 3, "normal nonzero GUI session does not cancel its own query");
    auto withUnavailable = sources;
    withUnavailable.push_back({"loading", "Loading disk", "/Volumes/Loading", false, true, nullptr});
    check(queryIndexDatabases(withUnavailable, "common", 100).size() == 8,
          "unavailable engines do not suppress results from usable databases");
    check(queryIndexDatabases({}, "common", 100).empty(), "empty database catalog returns no results");

    // Exercise the actual HTTP routing and serialization with the same catalog.
    HttpServer server;
    HttpServer::AdminCallbacks callbacks;
    callbacks.onGetDatabases = [sources] { return sources; };
    server.setAdminCallbacks(std::move(callbacks));
    const uint16_t port = static_cast<uint16_t>(21000 + (::getpid() % 1000));
    const bool started = server.start(port, [local] { return local; }, [] { return std::shared_ptr<ContentIndex>{}; });
    check(started, "database HTTP test server starts");
    if (!started) return;
    auto response = databaseTestHttpGet(port, "/api/databases");
    check(response.find("200 OK") != std::string::npos && response.find("\"count\":3") != std::string::npos &&
          response.find("Photos \\\"A\\\"") != std::string::npos && response.find("\"online\":false") != std::string::npos,
          "HTTP database catalog includes offline metadata and escapes disk names");
    response = databaseTestHttpGet(port, "/api/search?q=common&limit=3");
    check(response.find("\"databaseID\":\"local\"") != std::string::npos &&
          response.find("\"databaseID\":\"disk-a\"") != std::string::npos &&
          response.find("\"databaseID\":\"disk-b\"") != std::string::npos &&
          response.find("\"count\":3") != std::string::npos,
          "HTTP default search spans all databases under one result limit");
    response = databaseTestHttpGet(port, "/api/search?q=common&database=disk-a");
    check(response.find("common_external.txt") != std::string::npos &&
          response.find("common_local_") == std::string::npos && response.find("\"online\":false") != std::string::npos,
          "HTTP database parameter selects an offline disk without leaking local results");
    response = databaseTestHttpGet(port, "/api/search?q=common&database=local&trigram=0");
    check(response.find("\"count\":6") != std::string::npos && response.find("\"timing\":{") != std::string::npos &&
          response.find("\"lockWaitMs\":") != std::string::npos && response.find("multi-database") == std::string::npos,
          "HTTP local scope preserves the original per-engine benchmark timings");
    response = databaseTestHttpGet(port, "/api/search?q=common&database=missing");
    check(response.find("404 Not Found") != std::string::npos, "HTTP rejects unknown database IDs");
    response = databaseTestHttpGet(port, "/api/recent?database=disk-a&limit=1");
    check(response.find("common_external.txt") != std::string::npos && response.find("\"count\":1") != std::string::npos,
          "HTTP recent files obey the selected database");
    response = databaseTestHttpGet(port, "/api/recent?limit=1");
    check(response.find("\"databaseID\":\"disk-b\"") != std::string::npos && response.find("\"modTime\":1200") != std::string::npos,
          "HTTP global recent files select the newest record across every disk");
    response = databaseTestHttpGet(port, "/api/status");
    check(response.find("\"recordCount\":12") != std::string::npos && response.find("\"liveRecordCount\":12") != std::string::npos,
          "HTTP status reports all persisted databases");
    server.stop();
}
