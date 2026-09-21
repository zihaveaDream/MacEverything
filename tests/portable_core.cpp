// Real production query/parser/string code; no FSEvents or UI substitutes.
#include "../MacEverything/Core/QueryParser.h"
#include <iostream>
#include <cstdlib>

static int passed = 0, failed = 0;
static void check(bool condition, const char* message) {
    if (condition) ++passed;
    else { ++failed; std::cerr << "FAIL: " << message << '\n'; }
}
#include "test_query_tokenizer.h"
#include "test_query_parser.h"
#include "test_rescan_debounce.h"
#include "test_query_boundaries.h"

int main() {
    runQueryTokenizerTests();
    runQueryParserTests();
    runRescanDebounceTests();
    runQueryBoundaryTests();
    runHttpFramingTests();
    std::cout << "Portable core: " << passed << " passed, " << failed << " failed\n";
    return failed ? 1 : 0;
}
