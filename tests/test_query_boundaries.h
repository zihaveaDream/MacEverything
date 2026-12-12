#pragma once
#include "../MacEverything/Core/QueryParser.h"
#include "../MacEverything/Core/HttpRequestBuffer.h"
#include <limits>

static void runQueryBoundaryTests() {
    auto invalid = [](const std::string& input) {
        auto ast = QueryParser::parse(input);
        return ast && ast->type == QueryNodeType::FILTER && ast->op == CompareOp::RANGE
            && ast->numVal1 == 1 && ast->numVal2 == 0;
    };
    for (const auto& query : {"size:.", "size:1.2.3mb", "size:>oops", "size:1wrong", "size:-1",
            "size:18446744073709551616", "size:18446744073709551615kb", "size:100..2",
            "size:..2", "size:2..", "size:", "dm:abcd-ef-gh", "dm:2024-13-01",
            "dm:2023-02-29", "dm:2024-04-31", "dm:2024-01-01junk", "dm:2024..2023",
            "dm:>unknown", "dm:last9999999999999999999999days", "dm:last0days"}) {
        bool result = false;
        try { result = invalid(query); } catch (...) {}
        check(result, query);
    }
    auto max = me::querySize("18446744073709551615");
    check(max && *max == std::numeric_limits<uint64_t>::max(), "uint64 maximum stays exact");
    check(me::querySize("1.5MB") == 1572864, "fractional megabytes");
    check(me::querySize("0") == 0, "zero is valid");
    check(me::querySize(".5kb") == 512, "fractional leading dot");
    check(!me::querySize(std::string(5000, '9') + ".5tb"), "huge decimal safely rejected");
    auto leap = QueryParser::parse("dm:2024-02-29");
    check(leap && leap->numVal2 - leap->numVal1 == 86399, "leap day has a full day");
    auto group = QueryParser::parse("<ext:cpp|ext:h> size:>1kb");
    check(group && group->type == QueryNodeType::AND && group->children.size() == 2,
        "closing angle terminates filter argument");
    if (group && group->children.size() == 2) {
        check(group->children[0]->type == QueryNodeType::OR, "both grouped extension alternatives survive");
        check(group->children[1]->numVal1 == 1024, "comparison still works after group");
    }
    auto whitespace = QueryTokenizer::tokenize("alpha\r\nbeta\vext:cpp\fsize:1kb");
    check(whitespace.size() == 5, "pasted multiline query uses all ASCII whitespace");
    auto deep = QueryParser::parse(std::string(10000, '<') + "foo" + std::string(10000, '>'));
    check(!deep, "excessive nesting fails without stack overflow");
    check(QueryParser::parse(std::string(100, '<') + "foo" + std::string(100, '>')) != nullptr,
        "ordinary nested query remains supported");
    auto quotedPath = QueryParser::parse("path:\"/My Documents\" ext:txt");
    check(quotedPath && quotedPath->children.size() == 2 && quotedPath->children[0]->filterArg == "/my documents",
        "quoted filter argument preserves spaces");
    auto quotedRegex = QueryParser::parse("<regex:\"a|b>c\"> type:file");
    check(quotedRegex && quotedRegex->children.size() == 2, "quoted regex composes with other filters");
    auto chained = QueryParser::parse("case:wfn:\"My Report.txt\"");
    check(chained && chained->caseSensitive && chained->mode == MatchMode::WHOLEFILENAME
        && chained->text == "My Report.txt", "case and whole filename modifiers compose");
    auto options = QueryParser::parse("case:<ww:<Alpha Beta ext:txt>>");
    check(options && options->children.size() == 3 && options->children[0]->caseSensitive
        && options->children[1]->caseSensitive && options->children[1]->mode == MatchMode::WHOLEWORD
        && options->children[2]->type == QueryNodeType::FILTER && options->children[2]->filterName == "ext",
        "group matching options preserve metadata filters and cover every term");
    auto rawCaseRegex = QueryParser::parse("case:regex:Alpha|Beta");
    check(rawCaseRegex && rawCaseRegex->mode == MatchMode::REGEX && rawCaseRegex->caseSensitive
        && rawCaseRegex->text == "Alpha|Beta", "case-sensitive raw regex consumes its whole expression");
    check(me::toLower("ÄBC") == "äbc", "Unicode lowercase uses real CoreFoundation");
    check(me::toLower("/Users/Projects/会议纪要-AZ.Txt") == "/users/projects/会议纪要-az.txt",
          "ASCII case folding preserves ideographs in full paths");
    check(me::toLower("数据-ÄBC.txt") == "数据-äbc.txt", "Mixed-script paths keep Unicode case mappings");
    check(me::normalizeNFC("e\xCC\x81") == "é", "Unicode normalization uses real CoreFoundation");

    // Calendar arithmetic must recompute DST at BOTH boundaries.
    const char* originalTZ = std::getenv("TZ");
    const std::string savedTZ = originalTZ ? originalTZ : "";
    const bool hadTZ = originalTZ;
    setenv("TZ", "America/New_York", 1); tzset();
    auto spring = QueryParser::parse("dm:2024-03-10");
    auto autumn = QueryParser::parse("dm:2024-11-03");
    check(spring && spring->numVal2 - spring->numVal1 + 1 == 23 * 3600, "DST spring day is 23 hours");
    check(autumn && autumn->numVal2 - autumn->numVal1 + 1 == 25 * 3600, "DST autumn day is 25 hours");
    if (hadTZ) setenv("TZ", savedTZ.c_str(), 1); else unsetenv("TZ");
    tzset();
}

static void runHttpFramingTests() {
    const std::string raw = "POST /api/content/config HTTP/1.1\r\nHost: localhost\r\ncOnTeNt-LeNgTh: 7\r\n\r\n{\"a\":1}";
    for (size_t split = 1; split < raw.size(); ++split) {
        HttpRequestBuffer request;
        request.append(std::string_view(raw).substr(0, split));
        check(!request.complete(), "fragment cannot be routed prematurely");
        request.append(std::string_view(raw).substr(split));
        check(request.complete() && request.request() == raw, "every TCP split point reconstructs the request");
    }
    HttpRequestBuffer bytes;
    for (char ch : raw) bytes.append(std::string_view(&ch, 1));
    check(bytes.complete() && bytes.request() == raw, "one-byte fragments");
    for (const auto& header : {"Content-Length: -1", "Content-Length: +1", "Content-Length: one",
            "Content-Length: 0\r\nCONTENT-LENGTH: 0", "Transfer-Encoding: chunked", "Content-Length : 0"}) {
        HttpRequestBuffer request;
        request.append(std::string("POST / HTTP/1.1\r\n") + header + "\r\n\r\n");
        check(request.error() == 400 && !request.complete(), header);
    }
    HttpRequestBuffer tooBig;
    tooBig.append("POST / HTTP/1.1\r\nContent-Length: 65537\r\n\r\n");
    check(tooBig.error() == 413, "body allocation is bounded");
    HttpRequestBuffer longHeader;
    longHeader.append(std::string(HttpRequestBuffer::maxHeaderBytes, 'x'));
    check(longHeader.error() == 431, "incomplete headers are bounded");
    HttpRequestBuffer truncated;
    truncated.append("POST / HTTP/1.1\r\nContent-Length: 7\r\n\r\n{}");
    check(!truncated.complete() && !truncated.error(), "truncated body never routes");
    HttpRequestBuffer get;
    get.append("GET /api/health HTTP/1.1\r\nHost: localhost\r\n\r\n");
    check(get.complete(), "GET without body remains valid");
}
