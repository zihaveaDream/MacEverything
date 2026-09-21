#include "../MacEverything/Core/SearchEngine.h"
#include "../MacEverything/Core/QueryParser.h"
#include "../MacEverything/Core/QueryFilterParser.h"
#include "../MacEverything/Core/HighlightHintExtractor.h"
#include <iostream>
#include <chrono>
#include <thread>
#include <filesystem>
#include <fstream>
#include <set>
#include "test_helpers.h"
#include "test_highlight_hints.h"
#include "test_preprocess_unified.h"
#include "test_extension_index.h"
#include "test_database_query.h"
#include "test_search_regressions.h"

int main() {
    gSkipPerformanceTests = true;
    runHighlightHintTests();
    runPreprocessUnifiedTests();
    runExtensionIndexTests();
    runDatabaseQueryTests();
    runSearchRegressionTests();
    runHttpLifecycleRegressionTests();
    runContentScopeRegressionTests();
    std::cout << "Portable engine: " << passed << " passed, " << failed << " failed\n";
    return failed ? 1 : 0;
}
