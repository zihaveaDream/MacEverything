#pragma once
#include "QueryNumber.h"
#include <string>
#include <string_view>

// One connection serves one request. TCP receive boundaries are unrelated to
// HTTP header/body boundaries; route only after the declared body is complete.
class HttpRequestBuffer {
public:
    static constexpr size_t maxHeaderBytes = 16384;
    static constexpr size_t maxBodyBytes = 65536;

    void append(std::string_view bytes) {
        if (complete() || error_) return;
        if (bytes.size() > maxHeaderBytes + maxBodyBytes - raw_.size()) { error_ = 413; return; }
        raw_.append(bytes);
        if (!headerBytes_) {
            const auto end = raw_.find("\r\n\r\n");
            if (end == std::string::npos) {
                if (raw_.size() >= maxHeaderBytes) error_ = 431;
                return;
            }
            headerBytes_ = end + 4;
            if (headerBytes_ > maxHeaderBytes) { error_ = 431; return; }
            parseHeaders();
        }
        if (complete()) raw_.resize(headerBytes_ + bodyBytes_);
    }

    bool complete() const { return !error_ && headerBytes_ && raw_.size() >= headerBytes_ + bodyBytes_; }
    int error() const { return error_; }
    const std::string& request() const { return raw_; }

private:
    static std::string_view trim(std::string_view value) {
        while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.remove_prefix(1);
        while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.remove_suffix(1);
        return value;
    }
    void parseHeaders() {
        std::string_view raw(raw_);
        const auto firstLine = raw.find("\r\n");
        const auto line = raw.substr(0, firstLine);
        const auto firstSpace = line.find(' '), lastSpace = line.rfind(' ');
        if (firstSpace == std::string_view::npos || lastSpace == firstSpace || firstSpace == 0
            || line.substr(firstSpace + 1, lastSpace - firstSpace - 1).empty()
            || (line.substr(lastSpace + 1) != "HTTP/1.1" && line.substr(lastSpace + 1) != "HTTP/1.0")) {
            error_ = 400; return;
        }
        bool haveLength = false;
        size_t pos = firstLine + 2;
        while (pos < headerBytes_ - 2) {
            const auto end = raw.find("\r\n", pos);
            const auto header = raw.substr(pos, end - pos);
            const auto colon = header.find(':');
            if (colon == std::string_view::npos || colon == 0) { error_ = 400; return; }
            std::string name(header.substr(0, colon));
            for (char& ch : name) {
                if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
                if (!(ch >= 'a' && ch <= 'z') && !(ch >= '0' && ch <= '9')
                    && std::string_view("!#$%&'*+-.^_`|~").find(ch) == std::string_view::npos) {
                    error_ = 400; return;
                }
            }
            const auto value = trim(header.substr(colon + 1));
            if (name == "transfer-encoding") { error_ = 400; return; }
            if (name == "content-length") {
                if (haveLength) { error_ = 400; return; }
                haveLength = true;
                const auto size = me::queryUnsigned(value);
                if (!size) { error_ = 400; return; }
                if (*size > maxBodyBytes) { error_ = 413; return; }
                bodyBytes_ = static_cast<size_t>(*size);
            }
            pos = end + 2;
        }
    }
    std::string raw_;
    size_t headerBytes_ = 0, bodyBytes_ = 0;
    int error_ = 0;
};
