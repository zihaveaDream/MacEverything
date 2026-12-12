#include "FlatIndexWriter.h"
#include "Logger.h"
#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstddef>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/uio.h>

FlatIndexWriter::FlatIndexWriter(const std::string& path) : path_(path) {}

bool FlatIndexWriter::exists() const {
    struct stat st;
    return stat(path_.c_str(), &st) == 0 && st.st_size > 0;
}

namespace {

// Keep the v6 length prefixes and payloads together so the CRC covers the
// exact bytes emitted, without switching a non-cached file to read mode.
bool encodeMetadata(const IndexMetadata& meta, std::string& bytes) {
    if (meta.extra.size() > UINT32_MAX) return false;
    auto appendLength = [&](uint32_t n) {
        bytes.append(reinterpret_cast<const char*>(&n), sizeof(n));
    };
    appendLength(static_cast<uint32_t>(meta.extra.size()));
    for (const auto& [key, value] : meta.extra) {
        for (const auto* text : {&key, &value}) {
            if (text->size() > UINT32_MAX || bytes.size() + sizeof(uint32_t) + text->size() > UINT32_MAX)
                return false;
            appendLength(static_cast<uint32_t>(text->size()));
            bytes.append(*text);
        }
    }
    return true;
}

// Darwin limits each writev to INT_MAX bytes. Split only large snapshots,
// and fail the whole replacement on a short write.
bool writeSnapshot(int fd, const std::vector<iovec>& parts) {
    size_t first = 0;
    while (first < parts.size()) {
        size_t end = first, bytes = 0;
        while (end < parts.size() && parts[end].iov_len <= INT_MAX - bytes)
            bytes += parts[end++].iov_len;
        if (end == first) return false;
        const auto written = writev(fd, parts.data() + first, static_cast<int>(end - first));
        if (written < 0 && errno == EINTR) continue;
        if (written != static_cast<ssize_t>(bytes)) return false;
        first = end;
    }
    return true;
}

} // namespace

bool FlatIndexWriter::readMetadataSection(const uint8_t* data, size_t len, IndexMetadata& meta) {
    if (len < sizeof(uint32_t)) return false;
    size_t pos = 0;

    uint32_t count;
    memcpy(&count, data + pos, sizeof(uint32_t));
    pos += sizeof(uint32_t);

    for (uint32_t i = 0; i < count; i++) {
        if (pos + sizeof(uint32_t) > len) return false;
        uint32_t kLen;
        memcpy(&kLen, data + pos, sizeof(uint32_t));
        pos += sizeof(uint32_t);
        if (pos + kLen > len) return false;
        std::string key(reinterpret_cast<const char*>(data + pos), kLen);
        pos += kLen;

        if (pos + sizeof(uint32_t) > len) return false;
        uint32_t vLen;
        memcpy(&vLen, data + pos, sizeof(uint32_t));
        pos += sizeof(uint32_t);
        if (pos + vLen > len) return false;
        std::string value(reinterpret_cast<const char*>(data + pos), vLen);
        pos += vLen;

        meta.extra[std::move(key)] = std::move(value);
    }
    return true;
}

// ---------------------------------------------------------------------------
// fullRewrite — serialize all SoA columns to v6 file
// ---------------------------------------------------------------------------

bool FlatIndexWriter::fullRewrite(SearchEngine& engine, const IndexMetadata& meta) {
    auto snap = engine.snapshotForV6();

    std::string metadata;
    if (!encodeMetadata(meta, metadata)) return false;

    Header header{};
    memcpy(header.magic, kMagic, 4);
    header.version = kVersion;
    header.recordCount = snap.origNamePool.entryCount();
    header.liveCount = snap.liveCount;
    header.timestamp = meta.timestamp > 0 ? meta.timestamp : static_cast<int64_t>(time(nullptr));
    header.lastEventId = meta.lastEventId;
    header.sectionCount = kSectionCount;
    header.headerCRC = IndexWAL::crc32(&header, offsetof(Header, headerCRC));

    // The snapshot, pool prefixes, metadata and table all outlive writev.
    // Reference the original columns without allocating a second file image.
    SectionEntry sections[kSectionCount]{};
    std::vector<iovec> parts;
    parts.reserve(2 + kSectionCount + 3 * 3); // header, table and four parts per pool
    auto append = [&](const void* data, size_t bytes) {
        auto* p = static_cast<const char*>(data);
        while (bytes) {
            const size_t n = std::min(bytes, static_cast<size_t>(INT_MAX));
            parts.push_back({const_cast<char*>(p), n});
            p += n;
            bytes -= n;
        }
    };
    append(&header, sizeof(header));
    append(sections, sizeof(sections));
    uint64_t offset = sizeof(header) + sizeof(sections);
    size_t index = 0;
    auto column = [&](uint32_t id, const auto& values) {
        const size_t bytes = values.size() * sizeof(*values.data());
        if (index >= kSectionCount || bytes > UINT32_MAX) return false;
        sections[index++] = {id, 0, offset, static_cast<uint32_t>(bytes),
                             IndexWAL::crc32(values.data(), bytes)};
        append(values.data(), bytes);
        offset += bytes;
        return true;
    };

    struct PoolLengths { uint32_t bytes, count; };
    PoolLengths original, lower, paths;
    auto pool = [&](uint32_t id, const StringPool& strings, PoolLengths& lengths) {
        const size_t entries = sizeof(StringPool::Entry) * strings.entryCount();
        const size_t bytes = 2 * sizeof(uint32_t) + strings.rawSize() + entries;
        if (index >= kSectionCount || bytes > UINT32_MAX) return false;
        lengths = {static_cast<uint32_t>(strings.rawSize()), strings.entryCount()};
        uint32_t crc = 0;
        auto part = [&](const void* data, size_t size) {
            crc = IndexWAL::extendCRC32(crc, data, size);
            append(data, size);
        };
        part(&lengths.bytes, sizeof(lengths.bytes));
        part(strings.rawBuffer(), lengths.bytes);
        part(&lengths.count, sizeof(lengths.count));
        part(strings.entries(), entries);
        sections[index++] = {id, 0, offset, static_cast<uint32_t>(bytes), crc};
        offset += bytes;
        return true;
    };

    if (!pool(kSectionNamesOrig, snap.origNamePool, original) ||
        !pool(kSectionNamesLower, snap.namePool, lower) ||
        !pool(kSectionPathPool, snap.pathPool, paths) ||
        !column(kSectionPathIndices, snap.pathIndices) ||
        !column(kSectionTypes, snap.types) ||
        !column(kSectionSizes, snap.sizes) ||
        !column(kSectionModTimes, snap.modTimes) ||
        !column(kSectionInodes, snap.inodes) ||
        !column(kSectionDevIds, snap.devIds) ||
        !column(kSectionMetadataKV, metadata) ||
        !column(kSectionBirthTimes, snap.birthTimes) ||
        !column(kSectionAccessTimes, snap.accessTimes) || index != kSectionCount) return false;

    const std::string tmpPath = path_ + ".tmp";
    const int fd = open(tmpPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) {
        LOG_ERROR("FlatIndexWriter", "Cannot open " << tmpPath << " for writing");
        return false;
    }
#ifdef F_NOCACHE
    fcntl(fd, F_NOCACHE, 1);
#endif
    bool durable = writeSnapshot(fd, parts) && fsync(fd) == 0;
    if (close(fd) != 0) durable = false;
    if (!durable) {
        remove(tmpPath.c_str());
        return false;
    }

    if (rename(tmpPath.c_str(), path_.c_str()) != 0) {
        remove(tmpPath.c_str());
        return false;
    }

    LOG_INFO("FlatIndexWriter", "v6 written: " << header.recordCount << " records ("
             << header.liveCount << " live), " << kSectionCount << " sections");
    return true;
}

// ---------------------------------------------------------------------------
// load — deserialize v6 file into SearchEngine via loadRecordsV6()
// ---------------------------------------------------------------------------

bool FlatIndexWriter::load(SearchEngine& engine, IndexMetadata* outMeta) {
    FILE* f = fopen(path_.c_str(), "rb");
    if (!f) return false;

    // Read header
    Header header{};
    if (fread(&header, sizeof(Header), 1, f) != 1) {
        fclose(f); return false;
    }

    // Verify magic
    if (memcmp(header.magic, kMagic, 4) != 0) {
        fclose(f); return false;
    }

    // Verify version
    if (header.version != kVersion) {
        LOG_ERROR("FlatIndexWriter", "Unknown v6 version: " << header.version);
        fclose(f); return false;
    }

    // Verify header CRC
    {
        uint8_t headerBytes[kHeaderSize];
        fseek(f, 0, SEEK_SET);
        if (fread(headerBytes, 1, kHeaderSize, f) != kHeaderSize) {
            fclose(f); return false;
        }
        uint32_t expectedCRC = IndexWAL::crc32(headerBytes, 36);
        if (header.headerCRC != expectedCRC) {
            LOG_ERROR("FlatIndexWriter", "Header CRC mismatch");
            fclose(f); return false;
        }
    }

    // Read section table
    struct stat info {};
    if (header.sectionCount > kSectionCountLegacy || fstat(fileno(f), &info) != 0 ||
        info.st_size < 0 || fseek(f, kHeaderSize, SEEK_SET) != 0) {
        fclose(f); return false;
    }
    const auto fileSize = static_cast<uint64_t>(info.st_size);
    const auto dataStart = kHeaderSize + header.sectionCount * sizeof(SectionEntry);
    std::vector<SectionEntry> sections(header.sectionCount);
    if (fread(sections.data(), sizeof(SectionEntry), header.sectionCount, f)
        != header.sectionCount) {
        fclose(f); return false;
    }

    // Build section lookup (sectionId -> index in sections array)
    // Use kSectionCountLegacy to support legacy files that include kSectionLowerPathPool
    uint32_t sectionIdx[kSectionCountLegacy + 1];
    memset(sectionIdx, 0xFF, sizeof(sectionIdx));
    for (uint32_t i = 0; i < header.sectionCount; i++) {
        uint32_t id = sections[i].sectionId;
        const auto& section = sections[i];
        if (id == 0 || id > kSectionCountLegacy || sectionIdx[id] != UINT32_MAX ||
            section.offset < dataStart || section.offset > fileSize ||
            section.byteLength > fileSize - section.offset) {
            fclose(f); return false;
        }
        sectionIdx[id] = i;
    }

    // Helper: read a section from file, verify CRC, return raw bytes
    auto readSectionRaw = [&](uint32_t sectionId, std::vector<uint8_t>& out) -> bool {
        if (sectionIdx[sectionId] == 0xFFFFFFFF) return false;
        const auto& entry = sections[sectionIdx[sectionId]];
        out.resize(entry.byteLength);
        fseek(f, static_cast<long>(entry.offset), SEEK_SET);
        if (fread(out.data(), 1, entry.byteLength, f) != entry.byteLength) {
            LOG_ERROR("FlatIndexWriter", "Failed to read section " << sectionId);
            return false;
        }
        uint32_t actualCRC = IndexWAL::crc32(out.data(), out.size());
        if (actualCRC != entry.crc32) {
            LOG_ERROR("FlatIndexWriter", "CRC mismatch for section " << sectionId);
            return false;
        }
        return true;
    };

    // A freshly restored column with capacity == size copies every row on
    // the first append. Leave at most one reconciliation batch of headroom
    // in the final allocation, before reading any bytes into it.
    const auto extra = [](size_t size, size_t cap) { return std::min(size / 64, cap); };
    // Helper: read StringPool section directly into buffer+entries vectors, then move
    auto readStringPoolDirect = [&](uint32_t sectionId, StringPool& pool, const char* name) -> bool {
        if (sectionIdx[sectionId] == 0xFFFFFFFF) {
            LOG_ERROR("FlatIndexWriter", "Missing section: " << name);
            return false;
        }
        const auto& entry = sections[sectionIdx[sectionId]];
        if (entry.byteLength < 8 || fseek(f, static_cast<long>(entry.offset), SEEK_SET) != 0)
            return false;
        uint32_t crc = 0;
        auto read = [&](void* data, size_t length) {
            if (length == 0) return true;
            if (fread(data, 1, length, f) != length) return false;
            crc = IndexWAL::extendCRC32(crc, data, length);
            return true;
        };
        uint32_t bytes = 0, count = 0;
        if (!read(&bytes, sizeof(bytes)) || bytes > entry.byteLength - 8) return false;
        std::vector<char> buffer;
        buffer.reserve(bytes + extra(bytes, 128 * 1024));
        buffer.resize(bytes);
        if (!read(buffer.data(), bytes) || !read(&count, sizeof(count))) return false;
        const size_t entryBytes = count * sizeof(StringPool::Entry);
        if (entryBytes != entry.byteLength - 8 - bytes) return false;
        std::vector<StringPool::Entry> entries;
        entries.reserve(count + extra(count, 2048));
        entries.resize(count);
        if (!read(entries.data(), entryBytes) || crc != entry.crc32) {
            LOG_ERROR("FlatIndexWriter", "Failed CRC or incomplete section " << name);
            return false;
        }
        for (const auto& e : entries) {
            if (e.offset > bytes || e.length > bytes - e.offset) return false;
        }
        pool.loadRaw(std::move(buffer), std::move(entries));
        return true;
    };

    // Helper: read array section directly into target vector (no intermediate buffer)
    auto readArrayDirect = [&]<typename T>(uint32_t sectionId, std::vector<T>& vec,
                                            uint32_t expectedCount, const char* name) -> bool {
        if (sectionIdx[sectionId] == 0xFFFFFFFF) {
            LOG_ERROR("FlatIndexWriter", "Missing section: " << name);
            return false;
        }
        const auto& entry = sections[sectionIdx[sectionId]];
        size_t expectedBytes = expectedCount * sizeof(T);
        if (entry.byteLength != expectedBytes) {
            LOG_ERROR("FlatIndexWriter", "Section " << name << " size mismatch: "
                      << entry.byteLength << " vs expected " << expectedBytes);
            return false;
        }
        vec.reserve(expectedCount + extra(expectedCount, 2048));
        vec.resize(expectedCount);
        fseek(f, static_cast<long>(entry.offset), SEEK_SET);
        if (fread(vec.data(), 1, expectedBytes, f) != expectedBytes) {
            LOG_ERROR("FlatIndexWriter", "Failed to read section " << name);
            return false;
        }
        // CRC verification in-place (no extra copy)
        uint32_t actualCRC = IndexWAL::crc32(reinterpret_cast<const uint8_t*>(vec.data()), expectedBytes);
        if (actualCRC != entry.crc32) {
            LOG_ERROR("FlatIndexWriter", "CRC mismatch for section " << name);
            return false;
        }
        return true;
    };

    // Read StringPool sections (with move semantics)
    StringPool origNamePool, namePool, pathPool;
    if (!readStringPoolDirect(kSectionNamesOrig, origNamePool, "NAMES_ORIG")) { fclose(f); return false; }
    if (!readStringPoolDirect(kSectionNamesLower, namePool, "NAMES_LOWER")) { fclose(f); return false; }
    if (!readStringPoolDirect(kSectionPathPool, pathPool, "PATH_POOL")) { fclose(f); return false; }
    // Legacy: skip kSectionLowerPathPool if present (computed on-the-fly now)
    // No error if missing — new v6 files don't include it.

    uint32_t n = origNamePool.entryCount();
    if (n != header.recordCount || n != namePool.entryCount() || header.liveCount > n) {
        fclose(f); return false;
    }

    // Read array sections directly into target vectors (in-place CRC)
    std::vector<uint32_t> pathIndices;
    std::vector<uint8_t> types;
    std::vector<uint64_t> sizes;
    std::vector<int64_t> modTimes;
    std::vector<uint64_t> inodes;
    std::vector<int32_t> devIds;

    if (!readArrayDirect(kSectionPathIndices, pathIndices, n, "PATH_INDICES")) { fclose(f); return false; }
    if (!readArrayDirect(kSectionTypes, types, n, "TYPES")) { fclose(f); return false; }
    if (!readArrayDirect(kSectionSizes, sizes, n, "SIZES")) { fclose(f); return false; }
    if (!readArrayDirect(kSectionModTimes, modTimes, n, "MOD_TIMES")) { fclose(f); return false; }
    if (!readArrayDirect(kSectionInodes, inodes, n, "INODES")) { fclose(f); return false; }
    if (!readArrayDirect(kSectionDevIds, devIds, n, "DEV_IDS")) { fclose(f); return false; }

    for (auto parent : pathIndices) {
        if (parent >= pathPool.entryCount()) { fclose(f); return false; }
    }

    // Optional columns: birthTimes and accessTimes (zero-fill if absent from older v6 files)
    std::vector<int64_t> birthTimes;
    std::vector<int64_t> accessTimes;
    if (sectionIdx[kSectionBirthTimes] != 0xFFFFFFFF) {
        if (!readArrayDirect(kSectionBirthTimes, birthTimes, n, "BIRTH_TIMES")) { fclose(f); return false; }
    }
    if (sectionIdx[kSectionAccessTimes] != 0xFFFFFFFF) {
        if (!readArrayDirect(kSectionAccessTimes, accessTimes, n, "ACCESS_TIMES")) { fclose(f); return false; }
    }

    // Metadata (optional)
    IndexMetadata meta;
    meta.formatVersion = 6;
    meta.timestamp = header.timestamp;
    meta.lastEventId = header.lastEventId;

    if (sectionIdx[kSectionMetadataKV] != 0xFFFFFFFF) {
        std::vector<uint8_t> metaRaw;
        if (!readSectionRaw(kSectionMetadataKV, metaRaw) ||
            !readMetadataSection(metaRaw.data(), metaRaw.size(), meta)) {
            fclose(f); return false;
        }
    }

    fclose(f);

    if (outMeta) *outMeta = std::move(meta);

    // Install into engine
    engine.loadRecordsV6(
        std::move(origNamePool),
        std::move(namePool),
        std::move(pathIndices),
        std::move(pathPool),
        std::move(types),
        std::move(sizes),
        std::move(modTimes),
        std::move(inodes),
        std::move(devIds),
        std::move(birthTimes),
        std::move(accessTimes)
    );

    LOG_INFO("FlatIndexWriter", "v6 loaded: " << n << " records, lastEventId="
             << header.lastEventId);
    return true;
}
