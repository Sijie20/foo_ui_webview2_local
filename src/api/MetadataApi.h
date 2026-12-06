#pragma once

#include "BridgeCore.h"
#include <cstdint>
#include <string>

namespace api::write_lock {
class WriteLockRegistry;
}

// Register all metadata editing related APIs
// metadata.write, metadata.writeBatch, metadata.embedArtwork, metadata.removeTag
// metadata.writeStatus, metadata.writeLocks
// metadata.read, metadata.readByPath, metadata.readRaw, metadata.readBatch
// metadata.probeBatchAsync, metadata.cancelProbe (async cancellable probe)
// metadata.removeEmbeddedArt, metadata.removeField (alias of removeTag)
// rating.set, rating.get (cross-namespace)
/** @brief Register the metadata.* / rating.* API handlers. */
void RegisterMetadataApi();

// Exposed for sibling APIs (e.g., LyricsApi embedded tag writing)
nlohmann::json MetadataWriteTags(const nlohmann::json& params);

// Shared process-wide write lock registry and requestId generator
// (reused by lyrics.save external .lrc writes and metadata.* writes).
api::write_lock::WriteLockRegistry& SharedWriteLockRegistry();
std::int64_t AllocateWriteRequestId();

// 取消指定窗口发起的所有在飞探测 (popup 关闭时调用)
void CancelAllProbesForWindow(const std::string& windowId);
