#pragma once

#include "IndexPersistence.h"

// Internal persistence barriers. The applied (RAM) cursor may advance after
// healthy(); an independently persisted catalog needs sync() first.
struct IndexDurability {
    static bool healthy(IndexPersistence& storage);
    static bool sync(IndexPersistence& storage);
    static bool needsRecovery(IndexPersistence& storage);
    // Only after a complete scan of every configured root. Keep the previous
    // watermark until both replacements are durable and a separate commit runs.
    static bool recoverAfterReconciliation(IndexPersistence& storage, IndexMetadata metadata,
                                           const std::function<bool()>& stillCurrent);
    static bool flushIfLarge(IndexPersistence& storage, const IndexMetadata& metadata);
    static bool removeDirectory(IndexPersistence& storage, const std::string& path);
    // A deferred commit syncs the WAL but leaves the durable cursor at the
    // previous snapshot, so the next startup will replay overlapping events.
    static bool commit(IndexPersistence& storage, const IndexMetadata& metadata,
                       bool allowDeferral = false);
};
