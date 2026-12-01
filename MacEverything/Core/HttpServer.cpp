#include "HttpServer.h"
#include "HttpRequestBuffer.h"
#include "SearchEngine.h"
#include "ContentIndex.h"
#include "ContentSearch.h"
#include "Logger.h"
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <poll.h>
#include <sstream>
#include <iomanip>
#include <chrono>
#include <algorithm>
#include <cstdlib>
#include <cerrno>
#include <thread>

// ---------------------------------------------------------------------------
// JSON helpers
// ---------------------------------------------------------------------------

static std::string jsonEscapeString(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b";  break;
            case '\f': out += "\\f";  break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out += static_cast<char>(c);
                }
                break;
        }
    }
    return out;
}

static std::string urlDecode(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            int hi = 0, lo = 0;
            auto hexVal = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            hi = hexVal(s[i + 1]);
            lo = hexVal(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out += static_cast<char>((hi << 4) | lo);
                i += 2;
                continue;
            }
        }
        if (s[i] == '+') {
            out += ' ';
        } else {
            out += s[i];
        }
    }
    return out;
}

static void appendDatabaseFile(std::ostringstream& json, const FileRecord& record,
                               const std::string& databaseID, const std::string& databaseName,
                               bool online) {
    json << "{\"name\":\"" << jsonEscapeString(record.name) << "\""
         << ",\"path\":\"" << jsonEscapeString(SearchEngine::makeFullPath(record.path, record.name)) << "\""
         << ",\"type\":" << static_cast<int>(record.type)
         << ",\"size\":" << record.size
         << ",\"modTime\":" << record.modTime
         << ",\"databaseID\":\"" << jsonEscapeString(databaseID) << "\""
         << ",\"databaseName\":\"" << jsonEscapeString(databaseName) << "\""
         << ",\"online\":" << (online ? "true" : "false") << "}";
}

// ---------------------------------------------------------------------------
// HttpServer lifecycle
// ---------------------------------------------------------------------------

HttpServer::~HttpServer() {
    stop();
}

bool HttpServer::start(uint16_t port,
                       EngineGetter engineGetter,
                       ContentIndexGetter contentIndexGetter) {
    if (running_.load(std::memory_order_relaxed)) return true;

    getEngine_ = std::move(engineGetter);
    getContentIndex_ = std::move(contentIndexGetter);

    serverFd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (serverFd_ < 0) {
        LOG_ERROR("HttpServer", "socket() failed: " << strerror(errno));
        return false;
    }

    int opt = 1;
    ::setsockopt(serverFd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = inet_addr("127.0.0.1");

    // Retry bind on EADDRINUSE (previous instance may still be shutting down)
    constexpr int kMaxBindRetries = 5;
    bool bound = false;
    for (int attempt = 0; attempt < kMaxBindRetries; attempt++) {
        if (::bind(serverFd_, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0) {
            bound = true;
            break;
        }
        if (errno != EADDRINUSE || attempt == kMaxBindRetries - 1) {
            LOG_ERROR("HttpServer", "bind() failed on port " << port
                << " after " << (attempt + 1) << " attempt(s): " << strerror(errno));
            ::close(serverFd_);
            serverFd_ = -1;
            return false;
        }
        LOG_WARN("HttpServer", "bind() EADDRINUSE on port " << port
            << ", retry " << (attempt + 1) << "/" << kMaxBindRetries);
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }

    if (!bound) {
        ::close(serverFd_);
        serverFd_ = -1;
        return false;
    }

    if (::listen(serverFd_, 16) < 0) {
        LOG_ERROR("HttpServer", "listen() failed: " << strerror(errno));
        ::close(serverFd_);
        serverFd_ = -1;
        return false;
    }

    socklen_t addressLength = sizeof(addr);
    if (::getsockname(serverFd_, reinterpret_cast<sockaddr*>(&addr), &addressLength) == 0) {
        port_ = ntohs(addr.sin_port);
    } else port_ = port;
    running_.store(true, std::memory_order_release);
    acceptThread_ = std::thread(&HttpServer::acceptLoop, this);

    LOG_INFO("HttpServer", "Listening on 127.0.0.1:" << port_);
    return true;
}

void HttpServer::stop() {
    if (!running_.exchange(false, std::memory_order_acq_rel)) return;

    // Leave the descriptor value unchanged until the accept thread exits.
    // shutdown wakes poll/accept without racing descriptor reuse after close.
    if (serverFd_ >= 0) ::shutdown(serverFd_, SHUT_RDWR);
    if (acceptThread_.joinable()) acceptThread_.join();
    if (serverFd_ >= 0) {
        ::close(serverFd_);
        serverFd_ = -1;
    }
    {
        std::lock_guard<std::mutex> lock(connectionThreadsMutex_);
        for (auto& worker : connectionThreads_) {
            if (worker.thread.joinable()) worker.thread.join();
        }
        connectionThreads_.clear();
    }

    LOG_INFO("HttpServer", "Stopped");
}

bool HttpServer::isRunning() const {
    return running_.load(std::memory_order_relaxed);
}

uint16_t HttpServer::port() const {
    return port_;
}

void HttpServer::setAdminCallbacks(AdminCallbacks callbacks) {
    adminCallbacks_ = std::move(callbacks);
}

// ---------------------------------------------------------------------------
// Accept loop & connection handling
// ---------------------------------------------------------------------------

void HttpServer::acceptLoop() {
    while (running_.load(std::memory_order_relaxed)) {
        struct pollfd pfd{};
        pfd.fd = serverFd_;
        pfd.events = POLLIN;

        int ret = ::poll(&pfd, 1, 500);
        if (ret < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (ret == 0) continue; // timeout, check running_
        if (!running_.load(std::memory_order_acquire) || !(pfd.revents & POLLIN)) break;

        int clientFd = ::accept(serverFd_, nullptr, nullptr);
        if (clientFd < 0) continue;

        std::lock_guard<std::mutex> lock(connectionThreadsMutex_);
        for (auto it = connectionThreads_.begin(); it != connectionThreads_.end();) {
            if (it->finished->load(std::memory_order_acquire)) {
                it->thread.join();
                it = connectionThreads_.erase(it);
            } else ++it;
        }
        // Bound both live connections and retained thread handles.
        if (connectionThreads_.size() >= 32) { ::close(clientFd); continue; }
        auto finished = std::make_shared<std::atomic<bool>>(false);
        try {
            // Reserve before creating a joinable thread: allocation failure
            // during push_back must never destroy a live std::thread.
            connectionThreads_.reserve(32);
            connectionThreads_.push_back({std::thread([this, clientFd, finished] {
                handleConnection(clientFd);
                finished->store(true, std::memory_order_release);
            }), finished});
        } catch (const std::exception& error) {
            ::close(clientFd);
            LOG_WARN("HttpServer", "Cannot start request worker: " << error.what());
        }
    }
}

void HttpServer::handleConnection(int clientFd) {
    struct CloseSocket { int fd; ~CloseSocket() { ::close(fd); } } socketGuard{clientFd};
    struct timeval timeout{5, 0};
    ::setsockopt(clientFd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
#ifdef SO_NOSIGPIPE
    int noSignal = 1;
    ::setsockopt(clientFd, SOL_SOCKET, SO_NOSIGPIPE, &noSignal, sizeof(noSignal));
#endif
    std::string response;
    try {
        HttpRequestBuffer request;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!request.complete() && !request.error()) {
            const auto remaining = std::chrono::duration_cast<std::chrono::microseconds>(
                deadline - std::chrono::steady_clock::now()).count();
            if (remaining <= 0) break;
            struct timeval receiveTimeout{static_cast<time_t>(remaining / 1000000),
                static_cast<suseconds_t>(remaining % 1000000)};
            ::setsockopt(clientFd, SOL_SOCKET, SO_RCVTIMEO, &receiveTimeout, sizeof(receiveTimeout));
            char bytes[8192];
            const auto count = ::recv(clientFd, bytes, sizeof(bytes), 0);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) break;
            request.append(std::string_view(bytes, static_cast<size_t>(count)));
        }
        if (request.error()) response = errorResponse(request.error(), "Invalid or oversized HTTP request");
        else if (!request.complete()) response = errorResponse(408, "Incomplete HTTP request");
        else response = route(parseRequest(request.request()));
    } catch (const std::exception& error) {
        LOG_WARN("HttpServer", "Request failed: " << error.what());
        response = errorResponse(500, "Request failed");
    }

    // Send response (may need multiple writes for large payloads)
    const char* data = response.data();
    size_t remaining = response.size();
    while (remaining > 0) {
#ifdef MSG_NOSIGNAL
        ssize_t sent = ::send(clientFd, data, remaining, MSG_NOSIGNAL);
#else
        ssize_t sent = ::send(clientFd, data, remaining, 0);
#endif
        if (sent < 0 && errno == EINTR) continue;
        if (sent <= 0) break;
        data += sent;
        remaining -= static_cast<size_t>(sent);
    }

}

// ---------------------------------------------------------------------------
// HTTP parsing
// ---------------------------------------------------------------------------

HttpServer::HttpRequest HttpServer::parseRequest(const std::string& raw) {
    HttpRequest req;

    // Parse request line: "GET /path?query HTTP/1.1\r\n..."
    size_t methodEnd = raw.find(' ');
    if (methodEnd == std::string::npos) return req;
    req.method = raw.substr(0, methodEnd);

    size_t uriStart = methodEnd + 1;
    size_t uriEnd = raw.find(' ', uriStart);
    if (uriEnd == std::string::npos) uriEnd = raw.size();

    std::string uri = raw.substr(uriStart, uriEnd - uriStart);

    // Split path and query string
    size_t qPos = uri.find('?');
    if (qPos == std::string::npos) {
        req.path = uri;
    } else {
        req.path = uri.substr(0, qPos);
        std::string qs = uri.substr(qPos + 1);

        // Parse query parameters: key=value&key2=value2
        size_t pos = 0;
        while (pos < qs.size()) {
            size_t ampPos = qs.find('&', pos);
            std::string pair = (ampPos == std::string::npos)
                ? qs.substr(pos) : qs.substr(pos, ampPos - pos);

            size_t eqPos = pair.find('=');
            if (eqPos != std::string::npos) {
                std::string key = urlDecode(pair.substr(0, eqPos));
                std::string val = urlDecode(pair.substr(eqPos + 1));
                req.query[key] = val;
            }
            pos = (ampPos == std::string::npos) ? qs.size() : ampPos + 1;
        }
    }

    // Extract body (everything after \r\n\r\n)
    size_t headerEnd = raw.find("\r\n\r\n");
    if (headerEnd != std::string::npos) {
        req.body = raw.substr(headerEnd + 4);
    }

    return req;
}

// ---------------------------------------------------------------------------
// Routing
// ---------------------------------------------------------------------------

std::string HttpServer::route(const HttpRequest& req) {
    if (req.method == "GET") {
        if (req.path == "/api/search") {
            return handleSearch(req.query);
        } else if (req.path == "/api/search/content") {
            return handleContentSearch(req.query);
        } else if (req.path == "/api/recent") {
            return handleRecent(req.query);
        } else if (req.path == "/api/status") {
            return handleStatus();
        } else if (req.path == "/api/databases") {
            return handleDatabases();
        } else if (req.path == "/api/memory") {
            return handleMemory();
        } else if (req.path == "/api/health") {
            return handleHealth();
        } else if (req.path == "/api/content/config") {
            return handleGetContentConfig();
        }
    } else if (req.method == "POST") {
        if (req.path == "/api/index/rebuild") {
            return handleRebuildIndex();
        } else if (req.path == "/api/content/rebuild") {
            return handleRebuildContentIndex();
        } else if (req.path == "/api/content/config") {
            return handleSetContentConfig(req.body);
        }
    } else {
        return errorResponse(405, "Method not allowed");
    }

    return errorResponse(404, "Not found");
}

// ---------------------------------------------------------------------------
// Endpoint handlers
// ---------------------------------------------------------------------------

std::vector<IndexDatabaseSource> HttpServer::databaseSources() {
    if (adminCallbacks_.onGetDatabases) return adminCallbacks_.onGetDatabases();
    auto engine = getEngine_ ? getEngine_() : nullptr;
    if (!engine) return {};
    return {{"local", "This Mac", "/", true, false, std::move(engine)}};
}

std::string HttpServer::handleSearch(
        const std::unordered_map<std::string, std::string>& params) {
    auto qIt = params.find("q");
    if (qIt == params.end() || qIt->second.empty()) {
        return errorResponse(400, "Missing required parameter: q");
    }
    const std::string& keyword = qIt->second;

    uint32_t limit = 100;
    auto lIt = params.find("limit");
    if (lIt != params.end()) {
        char* endptr = nullptr;
        long v = std::strtol(lIt->second.c_str(), &endptr, 10);
        if (endptr != lIt->second.c_str() && v > 0) limit = static_cast<uint32_t>(std::min(v, 10000L));
    }

    bool useTrigram = true;
    auto tIt = params.find("trigram");
    if (tIt != params.end() && tIt->second == "0") {
        useTrigram = false;
    }

    auto sources = databaseSources();
    auto databaseIt = params.find("database");
    if (databaseIt != params.end() && !databaseIt->second.empty()) {
        std::erase_if(sources, [&](const auto& source) { return source.id != databaseIt->second; });
        if (sources.empty()) return errorResponse(404, "Unknown database");
    }
    if (std::none_of(sources.begin(), sources.end(), [](const auto& source) { return bool(source.engine); }))
        return errorResponse(503, "Engine not available");

    auto start = std::chrono::steady_clock::now();
    QueryTimingInfo timing;
    std::ostringstream json;
    json << "{\"results\":[";
    bool first = true;
    size_t resultCount = 0;
    if (sources.size() == 1) {
        // Keep per-engine timing intact for existing clients and benchmarks.
        const auto& source = sources.front();
        auto indices = source.engine->query(keyword, limit, useTrigram, timing);
        source.engine->forEachRecordWithPath(indices, [&](uint32_t, const FileRecord& record, const std::string&) {
            if (!first) json << ',';
            first = false;
            appendDatabaseFile(json, record, source.id, source.name, source.online);
            ++resultCount;
        });
    } else {
        auto results = queryIndexDatabases(sources, keyword, limit, 0, false, useTrigram);
        for (const auto& result : results) {
            if (!first) json << ',';
            first = false;
            appendDatabaseFile(json, result.record, result.databaseID, result.databaseName, result.online);
        }
        resultCount = results.size();
        timing.searchPath = "multi-database";
        timing.resultCount = static_cast<uint32_t>(resultCount);
        for (const auto& source : sources) if (source.engine)
            timing.totalRecords += source.engine->recordCount();
        timing.totalMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    }

    auto elapsed = std::chrono::steady_clock::now() - start;
    double ms = std::chrono::duration<double, std::milli>(elapsed).count();

    json << std::fixed << std::setprecision(2);
    json << "],\"count\":" << resultCount
         << ",\"queryTimeMs\":" << ms
         << ",\"timing\":{"
         << "\"totalMs\":" << timing.totalMs
         << ",\"lockWaitMs\":" << timing.lockWaitMs
         << ",\"trigramMs\":" << timing.trigramMs
         << ",\"phase1Ms\":" << timing.phase1Ms
         << ",\"phase2Ms\":" << timing.phase2Ms
         << ",\"sortMs\":" << timing.sortMs
         << ",\"lockHeldMs\":" << timing.lockHeldMs
         << ",\"totalRecords\":" << timing.totalRecords
         << ",\"candidates\":" << timing.candidates
         << ",\"nameMatches\":" << timing.nameMatches
         << ",\"pathMatches\":" << timing.pathMatches
         << ",\"resultCount\":" << timing.resultCount
         << ",\"usedTrigram\":" << (timing.usedTrigram ? "true" : "false")
         << ",\"searchPath\":\"" << timing.searchPath << "\""
         << "}}";

    return jsonResponse(200, json.str());
}

std::string HttpServer::handleContentSearch(
        const std::unordered_map<std::string, std::string>& params) {
    auto qIt = params.find("q");
    if (qIt == params.end() || qIt->second.empty()) {
        return errorResponse(400, "Missing required parameter: q");
    }
    const std::string& keyword = qIt->second;

    uint32_t limit = 100;
    auto lIt = params.find("limit");
    if (lIt != params.end()) {
        char* endptr = nullptr;
        long v = std::strtol(lIt->second.c_str(), &endptr, 10);
        if (endptr != lIt->second.c_str() && v > 0) limit = static_cast<uint32_t>(std::min(v, 10000L));
    }

    auto contentIndex = getContentIndex_();
    if (!contentIndex) {
        return errorResponse(503, "Content index not available");
    }
    auto engine = getEngine_();
    if (!engine) return errorResponse(503, "Engine not available");

    auto matches = searchFileContents(*engine, *contentIndex, keyword, limit);

    std::ostringstream json;
    json << "{\"results\":[";

    bool first = true;
    for (const auto& match : matches) {

        if (!first) json << ',';
        first = false;
        json << "{\"fileName\":\"" << jsonEscapeString(match.fileName) << "\""
             << ",\"filePath\":\"" << jsonEscapeString(match.filePath) << "\""
             << ",\"snippet\":\"" << jsonEscapeString(match.snippet) << "\""
             << ",\"matchOffset\":" << match.matchOffset
             << "}";
    }

    json << "],\"count\":" << matches.size() << "}";
    return jsonResponse(200, json.str());
}

std::string HttpServer::handleRecent(
        const std::unordered_map<std::string, std::string>& params) {
    uint32_t limit = 100;
    auto lIt = params.find("limit");
    if (lIt != params.end()) {
        char* endptr = nullptr;
        long v = std::strtol(lIt->second.c_str(), &endptr, 10);
        if (endptr != lIt->second.c_str() && v > 0) limit = static_cast<uint32_t>(std::min(v, 10000L));
    }

    auto sources = databaseSources();
    auto databaseIt = params.find("database");
    if (databaseIt != params.end() && !databaseIt->second.empty()) {
        std::erase_if(sources, [&](const auto& source) { return source.id != databaseIt->second; });
        if (sources.empty()) return errorResponse(404, "Unknown database");
    }
    if (std::none_of(sources.begin(), sources.end(), [](const auto& source) { return bool(source.engine); }))
        return errorResponse(503, "Engine not available");

    auto results = queryIndexDatabases(sources, "", limit, 0, true);

    std::ostringstream json;
    json << "{\"results\":[";

    bool first = true;
    for (const auto& result : results) {
        if (!first) json << ',';
        first = false;
        appendDatabaseFile(json, result.record, result.databaseID, result.databaseName, result.online);
    }

    json << "],\"count\":" << results.size() << "}";
    return jsonResponse(200, json.str());
}

std::string HttpServer::handleStatus() {
    auto sources = databaseSources();
    auto contentIndex = getContentIndex_();
    uint64_t records = 0, liveRecords = 0;
    bool phase2Pending = false;
    for (const auto& source : sources) {
        if (!source.engine) continue;
        records += source.engine->recordCount();
        liveRecords += source.engine->liveRecordCount();
        phase2Pending = phase2Pending || source.engine->isPhase2Pending();
    }
    std::ostringstream json;
    json << "{\"recordCount\":" << records
         << ",\"liveRecordCount\":" << liveRecords
         << ",\"phase2Pending\":" << (phase2Pending ? "true" : "false")
         << ",\"databaseCount\":" << sources.size()
         << ",\"contentIndexedFileCount\":"
         << (contentIndex ? contentIndex->indexedFileCount() : 0)
         << "}";
    return jsonResponse(200, json.str());
}

std::string HttpServer::handleDatabases() {
    const auto sources = databaseSources();
    std::ostringstream json;
    json << "{\"databases\":[";
    bool first = true;
    for (const auto& source : sources) {
        if (!first) json << ',';
        first = false;
        json << "{\"id\":\"" << jsonEscapeString(source.id) << "\""
             << ",\"name\":\"" << jsonEscapeString(source.name) << "\""
             << ",\"mountPath\":\"" << jsonEscapeString(source.mountPath) << "\""
             << ",\"online\":" << (source.online ? "true" : "false")
             << ",\"syncing\":" << (source.syncing ? "true" : "false")
             << ",\"recordCount\":" << (source.engine ? source.engine->liveRecordCount() : 0)
             << "}";
    }
    json << "],\"count\":" << sources.size() << "}";
    return jsonResponse(200, json.str());
}

std::string HttpServer::handleMemory() {
    auto engine = getEngine_();
    if (!engine) return errorResponse(503, "Engine not available");

    auto m = engine->memoryBreakdown();
    auto opts = engine->options();
    auto field = [](std::ostringstream& json, const char* name, size_t bytes, bool comma = true) {
        if (comma) json << ',';
        json << "\"" << name << "\":{\"bytes\":" << bytes
             << ",\"mib\":" << std::fixed << std::setprecision(2)
             << (static_cast<double>(bytes) / 1048576.0) << "}";
    };

    std::ostringstream json;
    json << "{\"recordCount\":" << engine->recordCount()
         << ",\"liveRecordCount\":" << engine->liveRecordCount()
         << ",\"options\":{"
         << "\"enablePinyinInitials\":" << (opts.enablePinyinInitials ? "true" : "false")
         << ",\"enablePathTrigramIndex\":" << (opts.enablePathTrigramIndex ? "true" : "false")
         << ",\"enablePathIndex\":" << (opts.enablePathIndex ? "true" : "false")
         << "},\"entries\":{"
         << "\"pathIndex\":" << m.pathIndexEntries
         << ",\"pathLookup\":" << m.pathLookupEntries
         << ",\"lowerPathLookup\":" << m.lowerPathLookupEntries
         << ",\"nameTrigram\":" << m.nameTrigramEntries
         << ",\"pinyinTrigram\":" << m.pinyinTrigramEntries
         << ",\"pathTrigram\":" << m.pathTrigramEntries
         << ",\"extensionIndex\":" << m.extensionIndexEntries
         << "},\"memory\":{";

    field(json, "totalApprox", m.totalApproxBytes, false);
    field(json, "origNamePool", m.origNamePoolBytes);
    field(json, "namePool", m.namePoolBytes);
    field(json, "pinyinInitialsPool", m.pinyinInitialsPoolBytes);
    field(json, "pathPool", m.pathPoolBytes);
    field(json, "pathIndices", m.pathIndicesBytes);
    field(json, "types", m.typesBytes);
    field(json, "sizes", m.sizesBytes);
    field(json, "modTimes", m.modTimesBytes);
    field(json, "inodes", m.inodesBytes);
    field(json, "devIds", m.devIdsBytes);
    field(json, "pathIndex", m.pathIndexApproxBytes);
    field(json, "pathLookup", m.pathLookupApproxBytes);
    field(json, "lowerPathLookup", m.lowerPathLookupApproxBytes);
    field(json, "nameTrigram", m.nameTrigramApproxBytes);
    field(json, "nameTrigramPostings", m.nameTrigramPostingBytes);
    field(json, "pinyinTrigram", m.pinyinTrigramApproxBytes);
    field(json, "pinyinTrigramPostings", m.pinyinTrigramPostingBytes);
    field(json, "pathTrigram", m.pathTrigramApproxBytes);
    field(json, "pathTrigramPostings", m.pathTrigramPostingBytes);
    field(json, "pathIdxToRecords", m.pathIdxToRecordsBytes);
    field(json, "extensionIndex", m.extensionIndexApproxBytes);
    field(json, "extensionIndexPostings", m.extensionIndexPostingBytes);
    json << "}}";

    return jsonResponse(200, json.str());
}

std::string HttpServer::handleHealth() {
    return jsonResponse(200, "{\"status\":\"ok\"}");
}

// ---------------------------------------------------------------------------
// Admin endpoint handlers
// ---------------------------------------------------------------------------

std::string HttpServer::handleRebuildIndex() {
    if (!adminCallbacks_.onRebuildIndex) {
        return errorResponse(503, "Admin callbacks not configured");
    }
    adminCallbacks_.onRebuildIndex();
    return jsonResponse(202, "{\"message\":\"Index rebuild started\"}");
}

std::string HttpServer::handleRebuildContentIndex() {
    if (!adminCallbacks_.onRebuildContentIndex) {
        return errorResponse(503, "Admin callbacks not configured");
    }
    adminCallbacks_.onRebuildContentIndex();
    return jsonResponse(202, "{\"message\":\"Content index rebuild started\"}");
}

std::string HttpServer::handleGetContentConfig() {
    if (!adminCallbacks_.onGetContentExtensions || !adminCallbacks_.onGetContentMaxFileSize) {
        return errorResponse(503, "Admin callbacks not configured");
    }

    auto exts = adminCallbacks_.onGetContentExtensions();
    uint64_t maxSize = adminCallbacks_.onGetContentMaxFileSize();

    std::ostringstream json;
    json << "{\"extensions\":[";
    for (size_t i = 0; i < exts.size(); ++i) {
        if (i > 0) json << ',';
        json << "\"" << jsonEscapeString(exts[i]) << "\"";
    }
    json << "],\"maxFileSize\":" << maxSize << "}";
    return jsonResponse(200, json.str());
}

std::string HttpServer::handleSetContentConfig(const std::string& body) {
    if (!adminCallbacks_.onSetContentConfig ||
        !adminCallbacks_.onGetContentExtensions ||
        !adminCallbacks_.onGetContentMaxFileSize) {
        return errorResponse(503, "Admin callbacks not configured");
    }

    // Simple JSON parsing for {"extensions":["a","b"],"maxFileSize":123}
    // Supports partial updates: only set fields present in the body.
    auto currentExts = adminCallbacks_.onGetContentExtensions();
    uint64_t currentMaxSize = adminCallbacks_.onGetContentMaxFileSize();

    bool hasExtensions = false;
    std::vector<std::string> newExts;

    // Parse "extensions":[...]
    auto extPos = body.find("\"extensions\"");
    if (extPos != std::string::npos) {
        auto arrStart = body.find('[', extPos);
        auto arrEnd = body.find(']', arrStart);
        if (arrStart != std::string::npos && arrEnd != std::string::npos) {
            hasExtensions = true;
            std::string arrContent = body.substr(arrStart + 1, arrEnd - arrStart - 1);
            // Extract quoted strings
            size_t pos = 0;
            while (pos < arrContent.size()) {
                auto qStart = arrContent.find('"', pos);
                if (qStart == std::string::npos) break;
                auto qEnd = arrContent.find('"', qStart + 1);
                if (qEnd == std::string::npos) break;
                newExts.push_back(arrContent.substr(qStart + 1, qEnd - qStart - 1));
                pos = qEnd + 1;
            }
        }
    }

    // Parse "maxFileSize":number
    uint64_t newMaxSize = currentMaxSize;
    auto msPos = body.find("\"maxFileSize\"");
    if (msPos != std::string::npos) {
        auto colonPos = body.find(':', msPos + 13);
        if (colonPos != std::string::npos) {
            size_t numStart = colonPos + 1;
            while (numStart < body.size() && body[numStart] == ' ') ++numStart;
            size_t numEnd = numStart;
            while (numEnd < body.size() && body[numEnd] >= '0' && body[numEnd] <= '9') ++numEnd;
            if (numEnd > numStart) {
                newMaxSize = std::stoull(body.substr(numStart, numEnd - numStart));
            }
        }
    }

    const auto& finalExts = hasExtensions ? newExts : currentExts;
    adminCallbacks_.onSetContentConfig(finalExts, newMaxSize);

    // Build response
    std::ostringstream json;
    json << "{\"message\":\"Content config updated\",\"extensions\":[";
    for (size_t i = 0; i < finalExts.size(); ++i) {
        if (i > 0) json << ',';
        json << "\"" << jsonEscapeString(finalExts[i]) << "\"";
    }
    json << "],\"maxFileSize\":" << newMaxSize << "}";
    return jsonResponse(200, json.str());
}

// ---------------------------------------------------------------------------
// HTTP response builders
// ---------------------------------------------------------------------------

std::string HttpServer::jsonResponse(int status, const std::string& body) {
    const char* statusText = "OK";
    switch (status) {
        case 200: statusText = "OK"; break;
        case 202: statusText = "Accepted"; break;
        case 400: statusText = "Bad Request"; break;
        case 404: statusText = "Not Found"; break;
        case 405: statusText = "Method Not Allowed"; break;
        case 500: statusText = "Internal Server Error"; break;
        case 503: statusText = "Service Unavailable"; break;
    }

    std::ostringstream resp;
    resp << "HTTP/1.1 " << status << " " << statusText << "\r\n"
         << "Content-Type: application/json; charset=utf-8\r\n"
         << "Content-Length: " << body.size() << "\r\n"
         << "Connection: close\r\n"
         << "\r\n"
         << body;
    return resp.str();
}

std::string HttpServer::errorResponse(int status, const std::string& message) {
    std::string body = "{\"error\":\"" + jsonEscapeString(message) + "\"}";
    return jsonResponse(status, body);
}
