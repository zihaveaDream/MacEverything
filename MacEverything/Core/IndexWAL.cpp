#include "CollectorMetrics.h"
#include "IndexWAL.h"
#include "Logger.h"
#include <cstring>
#include <unistd.h>
#include <array>
#include <cerrno>
#include <sys/stat.h>

// ── CRC32 (ISO 3309 / zlib polynomial 0xEDB88320) ──
// Uses ARM CRC32 hardware instructions on Apple Silicon and a slicing-by-4
// software table on other architectures.

#if defined(__aarch64__) && defined(__APPLE__)
#include <arm_acle.h>

namespace {
constexpr size_t kLaneBytes = 1024;
constexpr size_t kLanes = 4;

// Advancing the raw CRC by one lane of zero bytes is linear over XOR.
// Compute the result for each input bit, then group the bits by byte so
// each lane merge takes four lookups. No initialization on the first save.
constexpr auto makeCRCShiftTable() {
    std::array<std::array<uint32_t, 256>, 4> table{};
    auto shiftBit = [](uint32_t crc) { return (crc >> 1) ^ ((crc & 1) ? 0xEDB88320u : 0u); };
    uint32_t basis = 1u << 31;
    for (size_t i = 0; i < kLaneBytes * 8; ++i) basis = shiftBit(basis);
    for (int bit = 31; bit >= 0; --bit) {
        for (unsigned value = 0; value < 256; ++value)
            if (value & (1u << (bit % 8))) table[bit / 8][value] ^= basis;
        basis = shiftBit(basis);
    }
    return table;
}

uint32_t shiftCRCByLane(uint32_t crc) {
    static constexpr auto table = makeCRCShiftTable();
    return table[0][crc & 0xFF] ^ table[1][(crc >> 8) & 0xFF] ^
           table[2][(crc >> 16) & 0xFF] ^ table[3][crc >> 24];
}
} // namespace

uint32_t IndexWAL::extendCRC32(uint32_t previous, const void* data, size_t len) {
    auto* p = static_cast<const uint8_t*>(data);
    uint32_t crc = previous ^ 0xFFFFFFFF;

    // Interleave independent hardware CRC chains for large v6 sections.
    // Only the first lane inherits the incoming CRC. Fold in the zero-seeded
    // lanes in file order before continuing with the tail or next block.
    while (len >= kLanes * kLaneBytes) {
        uint32_t sums[kLanes] = {crc};
        for (size_t offset = 0; offset < kLaneBytes; offset += sizeof(uint64_t)) {
            for (size_t lane = 0; lane < kLanes; ++lane) {
                uint64_t word;
                memcpy(&word, p + lane * kLaneBytes + offset, sizeof(word));
                sums[lane] = __crc32d(sums[lane], word);
            }
        }
        crc = sums[0];
        for (size_t lane = 1; lane < kLanes; ++lane)
            crc = shiftCRCByLane(crc) ^ sums[lane];
        p += kLanes * kLaneBytes;
        len -= kLanes * kLaneBytes;
    }

    // Process 8 bytes at a time using hardware CRC32 (ISO polynomial)
    while (len >= 8) {
        uint64_t val;
        memcpy(&val, p, 8);
        crc = __crc32d(crc, val);
        p += 8;
        len -= 8;
    }
    // Process remaining 4 bytes
    if (len >= 4) {
        uint32_t val;
        memcpy(&val, p, 4);
        crc = __crc32w(crc, val);
        p += 4;
        len -= 4;
    }
    // Process remaining bytes one at a time
    while (len-- > 0) {
        crc = __crc32b(crc, *p++);
    }

    return crc ^ 0xFFFFFFFF;
}

#else
// Software fallback: slicing-by-4 CRC32

static const std::array<std::array<uint32_t, 256>, 4>& getCRC32Tables() {
    static const auto tables = [] {
        std::array<std::array<uint32_t, 256>, 4> tables{};
        // Build base table
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++)
                c = (c & 1) ? (0xEDB88320 ^ (c >> 1)) : (c >> 1);
            tables[0][i] = c;
        }
        // Build extended tables for slicing-by-4
        for (uint32_t i = 0; i < 256; i++) {
            tables[1][i] = (tables[0][i] >> 8) ^ tables[0][tables[0][i] & 0xFF];
            tables[2][i] = (tables[1][i] >> 8) ^ tables[0][tables[1][i] & 0xFF];
            tables[3][i] = (tables[2][i] >> 8) ^ tables[0][tables[2][i] & 0xFF];
        }
        return tables;
    }();
    return tables;
}

uint32_t IndexWAL::extendCRC32(uint32_t previous, const void* data, size_t len) {
    const auto& tables = getCRC32Tables();
    auto* p = static_cast<const uint8_t*>(data);
    uint32_t crc = previous ^ 0xFFFFFFFF;

    // Process 4 bytes at a time
    while (len >= 4) {
        uint32_t val;
        memcpy(&val, p, 4);
        crc ^= val;
        crc = tables[3][crc & 0xFF]
            ^ tables[2][(crc >> 8) & 0xFF]
            ^ tables[1][(crc >> 16) & 0xFF]
            ^ tables[0][(crc >> 24) & 0xFF];
        p += 4;
        len -= 4;
    }
    // Process remaining bytes
    while (len-- > 0) {
        crc = tables[0][(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    }

    return crc ^ 0xFFFFFFFF;
}

#endif

uint32_t IndexWAL::crc32(const void* data, size_t len) {
    return extendCRC32(0, data, len);
}

IndexWAL::~IndexWAL() {
    close();
}

bool IndexWAL::open(const std::string& walPath) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (file_) return false;

    path_ = walPath;
    file_ = fopen(walPath.c_str(), "ab");
    if (!file_) return false;

    // H-3: Write magic+version header if this is a new (empty) file
    const long pos = fseek(file_, 0, SEEK_END) == 0 ? ftell(file_) : -1;
    if (pos < 0) {
        fclose(file_);
        file_ = nullptr;
        return false;
    }
    failed_ = false;
    // A recovered segment may still have data in the OS cache after a
    // process crash. Its first explicit barrier must cover prior entries.
    headerPending_ = pos != 2 * sizeof(uint32_t);
    unflushedCount_ = 0;
    dirty_.store(false, std::memory_order_relaxed);
    if (pos == 0) {
        uint32_t magic = kMagic;
        uint32_t version = kVersion;
        if (fwrite(&magic, sizeof(uint32_t), 1, file_) != 1 ||
            fwrite(&version, sizeof(uint32_t), 1, file_) != 1 || fflush(file_) != 0) {
            fclose(file_);
            file_ = nullptr;
            return false;
        }
        currentSize_ = 2 * sizeof(uint32_t); // header: magic + version
    } else {
        currentSize_ = static_cast<size_t>(pos);
    }

    entryCount_ = 0;
    return true;
}

bool IndexWAL::append(WALOp op, const std::string& fullPath, const FileRecord& record) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!file_ || failed_) return false;
    const bool withRecord = op == WALOp::Add || op == WALOp::Update;
    if ((!withRecord && op != WALOp::Remove) || fullPath.size() > 65536 ||
        (withRecord && (record.name.size() > 65536 || record.path.size() > 65536)))
        return failUnlocked("invalid WAL entry");

    // Account for the CRC and every field before extending the segment.
    constexpr size_t recordBytes = 2 * sizeof(uint32_t) + sizeof(uint8_t) +
        2 * sizeof(uint64_t) + 3 * sizeof(int64_t) + sizeof(int32_t);
    const size_t bytes = sizeof(uint8_t) + 2 * sizeof(uint32_t) + fullPath.size() +
        (withRecord ? recordBytes + record.name.size() + record.path.size() : 0);
    if (currentSize_ > kMaxWALSize || bytes > kMaxWALSize - currentSize_)
        return failUnlocked("WAL segment capacity exceeded");

    auto& buf = buffer_;
    buf.clear();
    buf.reserve(bytes);
    uint8_t opByte = static_cast<uint8_t>(op);
    buf.append(reinterpret_cast<const char*>(&opByte), 1);

    uint32_t pathLen = static_cast<uint32_t>(fullPath.size());
    buf.append(reinterpret_cast<const char*>(&pathLen), sizeof(uint32_t));
    if (pathLen > 0) buf.append(fullPath.data(), pathLen);

    if (op == WALOp::Add || op == WALOp::Update) {
        // Serialize record fields into buffer
        uint32_t nameLen = static_cast<uint32_t>(record.name.size());
        buf.append(reinterpret_cast<const char*>(&nameLen), sizeof(uint32_t));
        if (nameLen > 0) buf.append(record.name.data(), nameLen);

        uint32_t rpathLen = static_cast<uint32_t>(record.path.size());
        buf.append(reinterpret_cast<const char*>(&rpathLen), sizeof(uint32_t));
        if (rpathLen > 0) buf.append(record.path.data(), rpathLen);

        buf.append(reinterpret_cast<const char*>(&record.type), sizeof(uint8_t));
        buf.append(reinterpret_cast<const char*>(&record.size), sizeof(uint64_t));
        int64_t mod = static_cast<int64_t>(record.modTime);
        buf.append(reinterpret_cast<const char*>(&mod), sizeof(int64_t));
        buf.append(reinterpret_cast<const char*>(&record.inode), sizeof(uint64_t));
        buf.append(reinterpret_cast<const char*>(&record.devId), sizeof(int32_t));
        int64_t birth = static_cast<int64_t>(record.birthTime);
        buf.append(reinterpret_cast<const char*>(&birth), sizeof(int64_t));
        int64_t access = static_cast<int64_t>(record.accessTime);
        buf.append(reinterpret_cast<const char*>(&access), sizeof(int64_t));
    }

    const uint32_t checksum = crc32(buf.data(), buf.size());
    buf.append(reinterpret_cast<const char*>(&checksum), sizeof(checksum));
    if (fwrite(buf.data(), 1, buf.size(), file_) != buf.size() || ferror(file_))
        return failUnlocked("write");
    currentSize_ += buf.size();
    ME_COUNT(wal_entries, 1);
    ME_COUNT(wal_bytes, buf.size());
    ++entryCount_;
    ++unflushedCount_;
    dirty_.store(true, std::memory_order_relaxed);

    if (bufferedWrites_) return true; // bounded startup, explicit end-of-replay barrier
    if (syncInterval_ && unflushedCount_ >= syncInterval_) return flushUnlocked(true);
    return inBatch_ || flushUnlocked(false);
}

IndexWAL::Batch::Batch(IndexWAL* wal) : wal_(wal) {
    if (!wal_) return;
    std::lock_guard<std::mutex> lock(wal_->mutex_);
    wal_->inBatch_ = true;
}

IndexWAL::Batch::~Batch() {
    if (!wal_) return;
    std::lock_guard<std::mutex> lock(wal_->mutex_);
    wal_->inBatch_ = false;
    if (!wal_->bufferedWrites_ && wal_->unflushedCount_) wal_->flushUnlocked(false);
}

std::vector<WALEntry> IndexWAL::readAll(const std::string& walPath) {
    ReadState state;
    return readChecked(walPath, state);
}

bool IndexWAL::ReadState::unchanged(const std::string& path) const {
    struct stat st {};
    if (lstat(path.c_str(), &st) != 0) return missing && errno == ENOENT;
    return !missing && S_ISREG(st.st_mode) && st.st_dev == device && st.st_ino == inode &&
        st.st_size == length && st.st_mtimespec.tv_sec == modified.tv_sec &&
        st.st_mtimespec.tv_nsec == modified.tv_nsec;
}

std::vector<WALEntry> IndexWAL::readChecked(const std::string& walPath, ReadState& state) {
    std::vector<WALEntry> entries;
    state = {};
    struct stat st {};
    if (lstat(walPath.c_str(), &st) != 0) {
        state.complete = state.missing = errno == ENOENT;
        return entries;
    }
    state.directory = S_ISDIR(st.st_mode);
    if (!S_ISREG(st.st_mode)) return entries;
    FILE* f = fopen(walPath.c_str(), "rb");
    if (!f) return entries;
    if (fstat(fileno(f), &st) || !S_ISREG(st.st_mode)) {
        fclose(f);
        return entries;
    }
    state.device = st.st_dev;
    state.inode = st.st_ino;
    state.length = st.st_size;
    state.modified = st.st_mtimespec;
    constexpr uint32_t header[] = {kMagic, kVersion};
    uint32_t actual[2] {};
    const size_t bytes = fread(actual, 1, sizeof(actual), f);
    if (bytes != sizeof(header) || memcmp(actual, header, sizeof(header)) != 0) {
        if (ferror(f)) {
            fclose(f);
            return entries;
        }
        if (memcmp(actual, header, bytes) == 0) {
            // An interrupted header write, including an empty newly-created segment.
            state.damagedTail = fclose(f) == 0;
            return entries;
        }
        // Legacy headerless logs start directly with an operation.
        const auto first = *reinterpret_cast<const uint8_t*>(actual);
        if (first < 1 || first > 3 || fseek(f, 0, SEEK_SET) != 0) {
            fclose(f);
            return entries;
        }
    }

    // Hash exactly the bytes read during decoding. Reuse one bounded scratch
    // buffer instead of seeking backwards and rereading each entry.
    std::string raw;
    auto read = [&](void* data, size_t bytes) {
        if (!bytes) return true;
        if (fread(data, 1, bytes, f) != bytes) return false;
        raw.append(static_cast<const char*>(data), bytes);
        return true;
    };
    auto field = [&](auto& value) { return read(&value, sizeof(value)); };
    auto string = [&](std::string& value) {
        uint32_t length;
        if (!field(length) || length > 65536) return false;
        value.resize(length);
        return read(value.data(), length);
    };
    while (true) {
        raw.clear();
        WALEntry entry;
        uint8_t op;
        if (!field(op)) {
            state.complete = feof(f) && !ferror(f);
            break;
        }
        if (op < 1 || op > 3 || !string(entry.fullPath)) break;
        entry.op = static_cast<WALOp>(op);
        if (entry.op != WALOp::Remove) {
            auto& r = entry.record;
            int64_t mod, birth, access;
            if (!string(r.name) || !string(r.path) || !field(r.type) || !field(r.size) ||
                !field(mod) || !field(r.inode) || !field(r.devId) || !field(birth) || !field(access))
                break;
            r.modTime = static_cast<time_t>(mod);
            r.birthTime = static_cast<time_t>(birth);
            r.accessTime = static_cast<time_t>(access);
        }
        uint32_t stored;
        if (fread(&stored, sizeof(stored), 1, f) != 1 || crc32(raw.data(), raw.size()) != stored)
            break;
        entries.push_back(std::move(entry));
    }
    // An I/O error or a future format cannot authorize retirement of this file.
    state.damagedTail = !state.complete && !ferror(f);
    if (fclose(f) != 0) state.complete = state.damagedTail = false;
    if (!state.complete) LOG_ERROR("IndexWAL", "Invalid WAL tail after " << entries.size() << " valid entries");
    return entries;
}

bool IndexWAL::failUnlocked(const char* operation) {
    if (!failed_) LOG_ERROR("IndexWAL", operation << " failed; segment closed to further appends");
    failed_ = true;
    return false;
}

bool IndexWAL::healthy() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return file_ && !failed_;
}

bool IndexWAL::flushUnlocked(bool durable) {
    if (!file_ || failed_) return false;
    if (unflushedCount_ == 0 && !headerPending_) return true;
    if (fflush(file_) != 0 || ferror(file_)) return failUnlocked("fflush");
    if (durable) {
        if (fsync(fileno(file_)) != 0) return failUnlocked("fsync");
        unflushedCount_ = 0;
        headerPending_ = false;
    }
    return true;
}

bool IndexWAL::syncChecked(bool verifyPath) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!flushUnlocked(true)) return false;
    if (!verifyPath) return true;
    // A descriptor may still fsync after unlink/replacement. Only a segment
    // discoverable by the next reader can justify an independent cursor.
    struct stat current {}, named {};
    if (fstat(fileno(file_), &current) || stat(path_.c_str(), &named) ||
        current.st_dev != named.st_dev || current.st_ino != named.st_ino ||
        current.st_size < 0 || static_cast<size_t>(current.st_size) != currentSize_)
        return failUnlocked("verify durable WAL identity");
    return true;
}

void IndexWAL::sync() {
    syncChecked();
}

void IndexWAL::setBufferedWrites(bool enabled) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (bufferedWrites_ == enabled) return;
    if (!enabled) flushUnlocked(true);
    bufferedWrites_ = enabled;
}

void IndexWAL::close() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (file_) {
        flushUnlocked(true);
        if (fclose(file_) != 0) failUnlocked("close");
        file_ = nullptr;
    }
}

void IndexWAL::closeAndDelete() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (file_) {
        fclose(file_);
        file_ = nullptr;
    }
    if (!path_.empty()) {
        remove(path_.c_str());
    }
    unflushedCount_ = 0;
    bufferedWrites_ = false;
}

void IndexWAL::updatePath(const std::string& newPath) {
    std::lock_guard<std::mutex> lock(mutex_);
    path_ = newPath;
}
