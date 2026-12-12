#pragma once
#include "FileRecord.h"
#include <string>
#include <vector>
#include <mutex>
#include <cstdio>
#include <cstdint>
#include <atomic>

enum class WALOp : uint8_t {
    Add    = 1,
    Remove = 2,
    Update = 3
};

struct WALEntry {
    WALOp op;
    std::string fullPath;
    FileRecord record; // populated for Add/Update, empty for Remove
};

class IndexWAL {
public:
    IndexWAL() = default;
    ~IndexWAL();

    IndexWAL(const IndexWAL&) = delete;
    IndexWAL& operator=(const IndexWAL&) = delete;

    /// Open WAL file for appending. Creates if not exists.
    bool open(const std::string& walPath);

    /// Append a mutation entry. Thread-safe.
    /// Data is flushed to OS buffers unless buffered startup writes are enabled;
    /// fsync is deferred in either mode.
    bool append(WALOp op, const std::string& fullPath, const FileRecord& record = {});

    /// Force fsync to disk. Call when you need durability guarantees.
    void sync();

    /// Read all valid entries from a WAL file (stops at first corrupt entry).
    static std::vector<WALEntry> readAll(const std::string& walPath);

    /// Number of entries written since open.
    uint64_t entryCount() const { std::lock_guard<std::mutex> lock(mutex_); return entryCount_; }

    /// True if append() has been called since the last clearDirty().
    bool isDirty() const { return dirty_.load(std::memory_order_relaxed); }
    void clearDirty() { dirty_.store(false, std::memory_order_relaxed); }

    /// Set the number of entries between automatic fsyncs (0 = never auto-fsync).
    void setSyncInterval(uint64_t entries) { std::lock_guard<std::mutex> lock(mutex_); syncInterval_ = entries; }

    /// Batch a bounded startup reconciliation without fflush per record. Turning
    /// buffering off flushes and fsyncs all pending data before returning.
    void setBufferedWrites(bool enabled);

    /// Current WAL file size in bytes.
    size_t currentSize() const { std::lock_guard<std::mutex> lock(mutex_); return currentSize_; }

    /// Close the WAL file (fsyncs pending data before closing).
    void close();

    /// Close and delete the WAL file.
    void closeAndDelete();

    /// Update the internal path after an external rename (e.g., compact rename).
    void updatePath(const std::string& newPath);

    bool isOpen() const { std::lock_guard<std::mutex> lock(mutex_); return file_ != nullptr; }

    /// CRC32 utility (ISO 3309 / zlib polynomial).
    static uint32_t crc32(const void* data, size_t len);

    /// Maximum WAL file size (50 MB). append() returns false when exceeded.
    static constexpr size_t kMaxWALSize = 50 * 1024 * 1024;

    /// H-3: WAL file header constants for format identification and versioning
    static constexpr uint32_t kMagic   = 0x57414C31; // "WAL1"
    static constexpr uint32_t kVersion = 1;

private:
    friend class FlatIndexWriter;
    static uint32_t extendCRC32(uint32_t previous, const void* data, size_t len);
    FILE* file_ = nullptr;
    std::string path_;
    uint64_t entryCount_ = 0;
    uint64_t unflushedCount_ = 0;
    uint64_t syncInterval_ = 64;  // fsync every 64 entries by default
    bool bufferedWrites_ = false;
    size_t currentSize_ = 0;
    std::atomic<bool> dirty_{false};
    mutable std::mutex mutex_;
    bool failed_ = false;
    bool headerPending_ = false;
    bool inBatch_ = false;
    std::string buffer_;

    friend class IndexPersistence;
    friend class SearchEngine;
    friend struct IndexDurability;
    bool healthy() const;
    bool syncChecked(bool verifyPath = false);
    bool flushUnlocked(bool durable);
    bool failUnlocked(const char* operation);
    struct ReadState {
        bool complete = false;
        bool damagedTail = false;
        bool missing = false;
        bool directory = false;
        uint64_t device = 0, inode = 0, length = 0;
        timespec modified {};
        bool unchanged(const std::string& path) const;
    };
    static std::vector<WALEntry> readChecked(const std::string& path, ReadState& state);

    // Scoped to one SearchEngine write-lock interval. The normal 64-operation
    // fsync bound remains in effect, even if a batch has many more entries.
    class Batch {
    public:
        explicit Batch(IndexWAL* wal);
        ~Batch();
        Batch(const Batch&) = delete;
        Batch& operator=(const Batch&) = delete;
    private:
        IndexWAL* wal_;
    };
};
