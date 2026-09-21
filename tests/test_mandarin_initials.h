#pragma once
#include "../MacEverything/Core/StringUtils.h"
#include <atomic>
#include <thread>
#include <utility>
#include <vector>

static void runMandarinInitialsTests() {
#if defined(__APPLE__)
    const std::vector<std::pair<std::string, std::string>> examples = {
        {"中文文档.txt", "zwwdtxt"},
        {"重要File.TXT", "zyfiletxt"},
        {"报告_2026-版本二.pdf", "bg2026bbepdf"},
        {"开发❤️資料🐈.MD", "kfzlmd"},
        {"中éß文🙂-123.TXT", "zw123txt"},
        {"PlainASCII-123.txt", ""},
        {"éß🙂.txt", ""},
        {"\U00020000-A😀", ""}, // supplementary ideographs retain existing behavior
        {"", ""},
        {std::string("\xff") + "中文", ""} // invalid UTF-8 must not produce partial keys
    };
    for (const auto& [input, expected] : examples) {
        CHECK(me::mandarinInitialsKey(input) == expected);
        CHECK(me::mandarinInitialsKey(input) == expected);
    }

    // Every new thread starts with an empty cache. Concurrent cold conversions
    // and repeated mixed-script filenames must produce the same search keys.
    std::atomic<bool> start{false};
    std::atomic<bool> correct{true};
    std::vector<std::thread> workers;
    for (int worker = 0; worker < 8; ++worker) {
        workers.emplace_back([&] {
            while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
            for (int round = 0; round < 100; ++round) {
                for (const auto& [input, expected] : examples) {
                    if (me::mandarinInitialsKey(input) != expected) correct = false;
                }
            }
        });
    }
    start.store(true, std::memory_order_release);
    for (auto& worker : workers) worker.join();
    CHECK(correct.load());
#endif
}
