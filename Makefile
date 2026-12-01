CXX = clang++
CXXFLAGS = -std=c++20 -O2 -Wall -Wextra -fblocks -fobjc-arc
FRAMEWORKS = -framework CoreServices -framework Foundation
CORE_SRCS = $(wildcard MacEverything/Core/*.cpp MacEverything/Core/*.mm)
CORE_HEADERS = $(wildcard MacEverything/Core/*.h)
TEST_HEADERS = $(wildcard tests/*.h)
HOMEBREW_PREFIX ?= /opt/homebrew
RE2_PREFIX ?= $(CURDIR)/third_party/re2
RE2_CFLAGS = -I$(RE2_PREFIX)/include
RE2_LDFLAGS = -L$(RE2_PREFIX)/lib -Wl,-rpath,$(RE2_PREFIX)/lib -lre2

# === Build targets ===
.PHONY: check-resources test-portable test-swift test-search-interactions test test-fast test-slow test-all test-asan test-tsan build clean app dmg daemon help

test_all: test_all.cpp $(CORE_SRCS) $(CORE_HEADERS) $(TEST_HEADERS)
	$(CXX) $(CXXFLAGS) $(RE2_CFLAGS) -I. -IMacEverything/Core test_all.cpp $(CORE_SRCS) $(FRAMEWORKS) $(RE2_LDFLAGS) -o $@

benchmark: benchmark.cpp $(CORE_SRCS)
	$(CXX) $(CXXFLAGS) $(RE2_CFLAGS) $(FRAMEWORKS) $(RE2_LDFLAGS) $^ -o $@

maceverything-daemon: MacEverything/CLI/daemon_main.cpp $(CORE_SRCS)
	$(CXX) $(CXXFLAGS) $(RE2_CFLAGS) $(FRAMEWORKS) $(RE2_LDFLAGS) -I. -IMacEverything/Core $^ -o $@

daemon: maceverything-daemon

# === Lint targets ===
lint-bridge:
	$(CXX) $(CXXFLAGS) $(RE2_CFLAGS) -fsyntax-only -fobjc-arc -x objective-c++ \
		-I. -IMacEverything/Core -IMacEverything/Bridge \
		MacEverything/Bridge/MacSearchBridge.mm \
		MacEverything/Bridge/MacSearchBridge+Content.mm

# === Sanitizer targets ===
test-asan: test_all.cpp $(CORE_SRCS)
	$(CXX) -std=c++20 -O1 -g -fblocks -fobjc-arc -fsanitize=address -fno-omit-frame-pointer $(RE2_CFLAGS) $(FRAMEWORKS) $(RE2_LDFLAGS) -I. -IMacEverything/Core $^ -o test_all_asan
	./test_all_asan --fast

test-tsan: test_all.cpp $(CORE_SRCS)
	$(CXX) -std=c++20 -O1 -g -fblocks -fobjc-arc -fsanitize=thread $(RE2_CFLAGS) $(FRAMEWORKS) $(RE2_LDFLAGS) -I. -IMacEverything/Core $^ -o test_all_tsan
	./test_all_tsan --fast

# === Test targets ===
test: test-fast

ifeq ($(shell uname -s),Darwin)
test-fast: test_all lint-bridge test-swift test-search-interactions check-resources
	./test_all --fast
else
test-fast: test-portable
endif

test-portable: check-resources
	bash scripts/run-portable-tests.sh
	bash scripts/run-swift-tests.sh

test-swift:
	bash scripts/run-swift-tests.sh

test-search-interactions:
	bash scripts/run-search-interaction-tests.sh

check-resources:
	python3 scripts/check-project-resources.py

test-slow: test_all
	./test_all --slow

test-all: test_all
	./test_all

# === Xcode build ===
app:
	scripts/build-release-dmgs.sh arm64

# === Package ===
dmg: app
	@echo "Created artifacts/MacEverything-arm64.dmg"

# === Cleanup ===
clean:
	rm -f test_all test_all_asan test_all_tsan benchmark maceverything-daemon
	rm -rf build/

# === Help ===
help:
	@echo "Available targets:"
	@echo "  make test       - Run fast unit tests (alias for test-fast)"
	@echo "  make test-fast  - Run local fast tests, skipping benchmarks/stress tests"
	@echo "  make test-portable - Run portable query, HTTP framing and Swift state checks"
	@echo "  make test-search-interactions - Run macOS tab/search regression tests"
	@echo "  make test-slow  - Run slow integration tests (Part 1, 4, 6)"
	@echo "  make test-all   - Run all tests"
	@echo "  make app        - Build MacEverything.app via Xcode"
	@echo "  make dmg        - Build + package into DMG"
	@echo "  make daemon     - Build CLI daemon (maceverything-daemon)"
	@echo "  make benchmark  - Build benchmark binary"
	@echo "  make clean      - Remove build artifacts"
