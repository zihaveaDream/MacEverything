#include "StringUtils.h"
#include "SIMDSearch.h"
#include <cctype>
#include <cstring>
#include <CoreFoundation/CoreFoundation.h>

namespace me {

static bool isAllAscii(const std::string& s) {
    for (unsigned char c : s) {
        if (c >= 128) return false;
    }
    return true;
}

static bool isCJKIdeograph(UniChar ch) {
    return (ch >= 0x3400 && ch <= 0x4DBF) ||
           (ch >= 0x4E00 && ch <= 0x9FFF) ||
           (ch >= 0xF900 && ch <= 0xFAFF);
}

// These BMP ranges are uncased and always encoded in three UTF-8 bytes.
// Defer every other non-ASCII sequence (including malformed input) to CF.
static UniChar readIdeograph(const std::string& s, size_t i) {
    if (s.size() - i < 3) return 0;
    const auto* bytes = reinterpret_cast<const unsigned char*>(s.data()) + i;
    if (bytes[0] < 0xe3 || bytes[0] > 0xef ||
        (bytes[1] & 0xc0) != 0x80 || (bytes[2] & 0xc0) != 0x80) return 0;
    UniChar ch = ((bytes[0] & 15) << 12) | ((bytes[1] & 63) << 6) | (bytes[2] & 63);
    return isCJKIdeograph(ch) ? ch : 0;
}

static bool asciiAndIdeographs(const std::string& s) {
    for (size_t i = 0; i < s.size(); ++i) {
        const auto c = static_cast<unsigned char>(s[i]);
        // Uppercase I can have a locale-specific mapping in a mixed name.
        if (!c || c == 'I') return false;
        if (c < 128) continue;
        if (!readIdeograph(s, i)) return false;
        i += 2;
    }
    return true;
}

std::string toLower(const std::string& s) {
    // ASCII fast-path — skip CoreFoundation for pure-ASCII strings
    // (>95% of filenames on typical systems). Uses NEON SIMD on ARM64.
    if (isAllAscii(s) || asciiAndIdeographs(s)) {
        std::string result = s;
        simdToLowerAscii(result.data(), result.size());
        return result;
    }

    // Unicode-aware lowercasing via CoreFoundation (non-ASCII only)
    CFStringRef cfStr = CFStringCreateWithBytes(kCFAllocatorDefault,
        reinterpret_cast<const UInt8*>(s.data()), static_cast<CFIndex>(s.size()),
        kCFStringEncodingUTF8, false);
    if (!cfStr) {
        std::string result(s.size(), '\0');
        for (size_t i = 0; i < s.size(); i++)
            result[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(s[i])));
        return result;
    }
    CFMutableStringRef mutable_ = CFStringCreateMutableCopy(kCFAllocatorDefault, 0, cfStr);
    CFRelease(cfStr);
    if (!mutable_) return s;
    CFStringLowercase(mutable_, CFLocaleGetSystem());

    CFIndex len = CFStringGetLength(mutable_);
    CFIndex maxBuf = CFStringGetMaximumSizeForEncoding(len, kCFStringEncodingUTF8) + 1;
    std::string result(static_cast<size_t>(maxBuf), '\0');
    if (!CFStringGetCString(mutable_, result.data(), maxBuf, kCFStringEncodingUTF8)) {
        CFRelease(mutable_);
        return s;
    }
    CFRelease(mutable_);
    result.resize(std::strlen(result.c_str()));
    return result;
}

static std::string normalizeCF(const std::string& s, CFStringNormalizationForm form) {
    if (s.empty() || isAllAscii(s)) return s;

    CFStringRef cfStr = CFStringCreateWithBytes(kCFAllocatorDefault,
        reinterpret_cast<const UInt8*>(s.data()), static_cast<CFIndex>(s.size()),
        kCFStringEncodingUTF8, false);
    if (!cfStr) return s;

    CFMutableStringRef mutable_ = CFStringCreateMutableCopy(kCFAllocatorDefault, 0, cfStr);
    CFRelease(cfStr);
    if (!mutable_) return s;

    CFStringNormalize(mutable_, form);

    CFIndex len = CFStringGetLength(mutable_);
    CFIndex maxBuf = CFStringGetMaximumSizeForEncoding(len, kCFStringEncodingUTF8) + 1;
    std::string result(static_cast<size_t>(maxBuf), '\0');
    if (!CFStringGetCString(mutable_, result.data(), maxBuf, kCFStringEncodingUTF8)) {
        CFRelease(mutable_);
        return s;
    }
    CFRelease(mutable_);
    result.resize(std::strlen(result.c_str()));
    return result;
}

static bool containsCJKIdeograph(CFStringRef s) {
    CFIndex len = CFStringGetLength(s);
    for (CFIndex i = 0; i < len; i++) {
        UniChar ch = CFStringGetCharacterAtIndex(s, i);
        if ((ch >= 0x3400 && ch <= 0x4DBF) ||
            (ch >= 0x4E00 && ch <= 0x9FFF) ||
            (ch >= 0xF900 && ch <= 0xFAFF)) {
            return true;
        }
    }
    return false;
}

static bool appendMandarinInitial(UniChar ch, std::string& out) {
    // Filenames reuse a small set of ideographs. Transform each successful
    // BMP character once per worker instead of repeatedly invoking ICU during
    // index loading. The 64 KiB thread-local table avoids cross-worker locks;
    // leave failures uncached so transient conversion errors can be retried.
    static thread_local char initials[0x10000] = {};
    if (const char initial = initials[ch]) {
        out.push_back(initial);
        return true;
    }

    UniChar chars[1] = {ch};
    CFStringRef single = CFStringCreateWithCharacters(kCFAllocatorDefault, chars, 1);
    if (!single) return false;

    CFMutableStringRef mutable_ = CFStringCreateMutableCopy(kCFAllocatorDefault, 0, single);
    CFRelease(single);
    if (!mutable_) return false;

    if (!CFStringTransform(mutable_, nullptr, kCFStringTransformMandarinLatin, false)) {
        CFRelease(mutable_);
        return false;
    }
    CFStringTransform(mutable_, nullptr, kCFStringTransformStripDiacritics, false);

    CFIndex len = CFStringGetLength(mutable_);
    CFIndex maxBuf = CFStringGetMaximumSizeForEncoding(len, kCFStringEncodingUTF8) + 1;
    std::string latin(static_cast<size_t>(maxBuf), '\0');
    if (!CFStringGetCString(mutable_, latin.data(), maxBuf, kCFStringEncodingUTF8)) {
        CFRelease(mutable_);
        return false;
    }
    CFRelease(mutable_);
    latin.resize(std::strlen(latin.c_str()));

    for (unsigned char c : latin) {
        if (std::isalpha(c)) {
            const char initial = static_cast<char>(std::tolower(c));
            initials[ch] = initial;
            out.push_back(initial);
            return true;
        }
    }
    return false;
}

std::string normalizeNFC(const std::string& s) {
    return normalizeCF(s, kCFStringNormalizationFormC);
}

std::string normalizeNFD(const std::string& s) {
    return normalizeCF(s, kCFStringNormalizationFormD);
}

std::string mandarinInitialsKey(const std::string& s) {
    if (s.empty() || isAllAscii(s)) return {};

    // Common filenames mix BMP ideographs and ASCII. Avoid allocating a
    // CFString for each name, but never publish a partially decoded key.
    std::string key;
    key.reserve(s.size());
    size_t pos = 0;
    while (pos < s.size()) {
        auto c = static_cast<unsigned char>(s[pos]);
        if (c < 128) {
            if (std::isalnum(c)) key.push_back(static_cast<char>(std::tolower(c)));
            ++pos;
        } else if (auto ch = readIdeograph(s, pos)) {
            appendMandarinInitial(ch, key);
            pos += 3;
        } else {
            break;
        }
    }
    if (pos == s.size()) return key;

    CFStringRef cfStr = CFStringCreateWithBytes(kCFAllocatorDefault,
        reinterpret_cast<const UInt8*>(s.data()), static_cast<CFIndex>(s.size()),
        kCFStringEncodingUTF8, false);
    if (!cfStr) return {};
    if (!containsCJKIdeograph(cfStr)) {
        CFRelease(cfStr);
        return {};
    }

    std::string result;
    result.reserve(s.size());
    CFIndex len = CFStringGetLength(cfStr);
    for (CFIndex i = 0; i < len; i++) {
        UniChar ch = CFStringGetCharacterAtIndex(cfStr, i);
        if (isCJKIdeograph(ch)) {
            appendMandarinInitial(ch, result);
            continue;
        }
        if (ch < 128 && std::isalnum(static_cast<unsigned char>(ch))) {
            result.push_back(static_cast<char>(
                std::tolower(static_cast<unsigned char>(ch))));
            continue;
        }
    }

    CFRelease(cfStr);
    return result;
}

} // namespace me
