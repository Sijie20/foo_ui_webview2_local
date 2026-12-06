#pragma once
// ============================================================
// WriteLockRegistry.h — 跨 API 共享的写锁与写终态注册表（SDK-free）
// ============================================================
//
// 供 metadata.write / metadata.writeBatch / metadata.removeTag 与 lyrics.save
// 共用同一写锁注册表与同一进程内 requestId 历史表，保证：
//   1. 同一物理文件（按卷号+文件ID 与规范化路径双键）不可被并发覆写；
//   2. 同步写入（如外挂 .lrc 文件写入）通过 ScopedWriteLock 在进入前查锁、
//      写入期间持锁，并在正常返回、提前返回或异常展开时必然释放锁；
//   3. 所有写入共用 metadata.writeLocks（活跃锁视图）与 metadata.writeStatus
//      （终态/进行中轮询视图）。
//
// 本头不依赖 foobar2000 SDK 与 wil，可直接在 gtest 单测工程中包含与测试。
// 包含要求：须在 pch.h（已引入 Windows.h）之后包含；测试工程须先包含 compat/fb2k_types.h。
// ============================================================

#include "api/generated/MetadataSchema.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace api::write_lock {

struct FileIdentity {
    std::string volumeSerial;
    std::string fileId;
    const char* errorMessage = nullptr;
    DWORD win32Error = ERROR_SUCCESS;
    bool notFound = false;
};

namespace detail {

class ScopedWin32Handle {
public:
    explicit ScopedWin32Handle(HANDLE handle = INVALID_HANDLE_VALUE) noexcept : m_handle(handle) {}
    ~ScopedWin32Handle() {
        if (Valid()) {
            ::CloseHandle(m_handle);
        }
    }

    ScopedWin32Handle(const ScopedWin32Handle&) = delete;
    ScopedWin32Handle& operator=(const ScopedWin32Handle&) = delete;

    bool Valid() const noexcept {
        return m_handle != nullptr && m_handle != INVALID_HANDLE_VALUE;
    }

    HANDLE Get() const noexcept { return m_handle; }

private:
    HANDLE m_handle = INVALID_HANDLE_VALUE;
};

inline std::string WideToUtf8Inline(std::wstring_view wide) {
    if (wide.empty()) return {};
    const int length = ::WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (length <= 0) return {};
    std::string utf8(static_cast<std::size_t>(length), '\0');
    ::WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), utf8.data(), length, nullptr, nullptr);
    return utf8;
}

}  // namespace detail

// 仅以 FILE_READ_ATTRIBUTES 打开以读取卷号与 128-bit 文件 ID，不触发云端占位文件水合。
inline FileIdentity ReadFileIdentity(const std::wstring& nativePath) {
    FileIdentity result;
    detail::ScopedWin32Handle file(::CreateFileW(
        nativePath.c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!file.Valid()) {
        result.win32Error = ::GetLastError();
        result.errorMessage = "Failed to open media file";
        result.notFound = result.win32Error == ERROR_FILE_NOT_FOUND ||
                          result.win32Error == ERROR_PATH_NOT_FOUND;
        return result;
    }

    FILE_ID_INFO info{};
    if (!::GetFileInformationByHandleEx(file.Get(), FileIdInfo, &info, sizeof(info))) {
        result.win32Error = ::GetLastError();
        result.errorMessage = "Failed to read file identity";
        return result;
    }

    result.volumeSerial = std::format("{:016X}", info.VolumeSerialNumber);
    result.fileId.reserve(32);
    for (const auto byte : info.FileId.Identifier) {
        result.fileId += std::format("{:02X}", static_cast<unsigned>(byte));
    }
    return result;
}

inline std::string MakeCanonicalPathKey(std::wstring widePath) {
    widePath = std::filesystem::path(widePath).lexically_normal().make_preferred().native();
    if (!widePath.empty()) {
        ::CharLowerBuffW(widePath.data(), static_cast<DWORD>(widePath.size()));
    }
    return "path:" + detail::WideToUtf8Inline(widePath);
}

struct WriteTarget {
    std::string path;
    std::string handlePath;
    int subsong = 0;
    std::string key;
    std::string canonicalKey;
};

inline WriteTarget MakeNativeFileWriteTarget(const std::string& displayPath,
                                             const std::wstring& nativePath,
                                             const std::string& handlePath = {},
                                             int subsong = 0) {
    WriteTarget target{displayPath, handlePath.empty() ? displayPath : handlePath, subsong, {}, {}};
    const auto identity = ReadFileIdentity(nativePath);
    if (!identity.errorMessage) {
        target.key = "id:" + identity.volumeSerial + ":" + identity.fileId;
    }
    target.canonicalKey = MakeCanonicalPathKey(nativePath);
    if (target.key.empty()) {
        target.key = target.canonicalKey;
    }
    return target;
}

inline const char* WriteCompletionStatus(unsigned code) noexcept {
    return code == 0 ? "success" : code == 1 ? "aborted" : "error";
}

inline double WriteTimestamp() {
    return static_cast<double>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
}

// Bridge handlers, update_info_async completion notifications and the expiry timer all
// run on foobar2000's main thread. Keep one process-wide registry for all WebViews and
// write APIs (metadata.* and lyrics.save).
class WriteLockRegistry {
public:
    using TimerCallback = void(CALLBACK*)(HWND, UINT, UINT_PTR, DWORD);

    explicit WriteLockRegistry(TimerCallback timerCallback = nullptr) noexcept
        : m_timerCallback(timerCallback) {}

    ~WriteLockRegistry() {
        StopTimer();
    }

    WriteLockRegistry(const WriteLockRegistry&) = delete;
    WriteLockRegistry& operator=(const WriteLockRegistry&) = delete;

    nlohmann::json Begin(std::int64_t requestId,
                         std::span<const WriteTarget* const> targets,
                         bool batch) {
        ExpireLocks();
        nlohmann::json busy = nlohmann::json::array();
        for (const auto* target : targets) {
            const auto* held = FindLock(m_files, target->key);
            if (!held) {
                // Also cover an identity query that starts/stops succeeding at a path,
                // or a tag writer replacing the file at that path before its callback.
                held = FindLock(m_paths, target->canonicalKey);
            }
            if (held) {
                const auto& holder = held->holder;
                busy.push_back({{"path", target->path},
                                {"subsong", target->subsong},
                                {"holder",
                                 {{"requestId", holder.requestId},
                                  {"path", holder.path},
                                  {"since", holder.since},
                                  {"subsong", holder.subsong}}}});
            }
        }
        if (!busy.empty() || targets.empty()) {
            return busy;
        }

        Locks files;
        Locks paths;
        const auto began = Clock::now();
        const auto since = WriteTimestamp();
        for (const auto* target : targets) {
            api::metadata::MetadataWriteLock holder;
            holder.key = target->key;
            holder.path = target->path;
            holder.handlePath = target->handlePath;
            holder.subsong = target->subsong;
            holder.requestId = requestId;
            holder.since = since;
            Reserve(files, target->key, holder, began);
            Reserve(paths, target->canonicalKey, holder, began);
        }

        HistoryEntry entry;
        entry.requestId = requestId;
        entry.began = began;
        entry.dispatchedAt = since;
        entry.remaining = targets.size();
        if (!batch) {
            entry.path = targets.front()->path;
            entry.handlePath = targets.front()->handlePath;
            entry.subsong = targets.front()->subsong;
        }
        m_history[m_next] = std::move(entry);
        m_next = (m_next + 1) % m_history.size();

        // All clashes were checked and both maps' nodes were allocated locally.
        m_files.merge(files);
        m_paths.merge(paths);
        if (!m_timer && m_timerCallback) {
            m_timer = ::SetTimer(nullptr, 0, 1000, m_timerCallback);
        }
        return busy;
    }

    void Finish(const WriteTarget& target,
                std::int64_t requestId,
                std::optional<unsigned> code) noexcept {
        Release(m_files, target.key, requestId);
        Release(m_paths, target.canonicalKey, requestId);
        if (m_files.empty()) {
            StopTimer();
        }

        auto* entry = FindStatus(requestId);
        if (!entry) {
            return;
        }
        if (code) {
            entry->completedAt = WriteTimestamp();
            if (!entry->code || CompletionRank(*code) > CompletionRank(*entry->code)) {
                entry->code = code;
            }
        }
        if (--entry->remaining == 0 && !entry->code) {
            // Every dispatch threw before producing a callback, or was aborted pre-dispatch.
            *entry = {};
        }
    }

    api::metadata::WriteStatusResult Status(std::int64_t requestId) {
        api::metadata::WriteStatusResult result;
        result.requestId = requestId;
        const auto* entry = FindStatus(requestId);
        if (!entry) {
            result.phase = "unknown";
            return result;
        }
        result.phase = "pending";
        result.path = entry->path;
        result.handlePath = entry->handlePath;
        result.subsong = entry->subsong;
        result.dispatchedAt = entry->dispatchedAt;
        if (entry->remaining == 0) {
            const auto code = *entry->code;
            result.phase = code == 0 ? "applied" : code == 1 ? "cancelled" : "rejected";
            result.code = code;
            result.status = WriteCompletionStatus(code);
            result.completedAt = entry->completedAt;
        }
        return result;
    }

    api::metadata::WriteLocksResult List() {
        ExpireLocks();
        api::metadata::WriteLocksResult result;
        result.locks.reserve(m_files.size());
        for (const auto& [key, active] : m_files) {
            result.locks.push_back(active.holder);
        }
        return result;
    }

    void ExpireLocks() {
        const auto now = Clock::now();
        const auto expired = [now](const auto& pair) { return pair.second.expires <= now; };
        std::erase_if(m_files, expired);
        std::erase_if(m_paths, expired);
        if (m_files.empty()) {
            StopTimer();
        }
    }

    void OnTimerFired(UINT_PTR id) {
        if (m_timer != 0 && m_timer == id) {
            ExpireLocks();
        }
    }

    void StopTimer() noexcept {
        if (m_timer) {
            ::KillTimer(nullptr, m_timer);
            m_timer = 0;
        }
    }

private:
    using Clock = std::chrono::steady_clock;
    static constexpr auto kLockLifetime = std::chrono::seconds(120);
    static constexpr auto kHistoryLifetime = std::chrono::minutes(15);

    struct Lock {
        api::metadata::MetadataWriteLock holder;
        Clock::time_point expires;
        std::size_t remaining = 0;
    };
    using Locks = std::map<std::string, Lock>;

    struct HistoryEntry {
        std::int64_t requestId = 0;
        Clock::time_point began{};
        double dispatchedAt = 0;
        std::size_t remaining = 0;
        std::optional<std::string> path;
        std::optional<std::string> handlePath;
        std::optional<std::int64_t> subsong;
        std::optional<unsigned> code;
        std::optional<double> completedAt;
    };

    static int CompletionRank(unsigned code) noexcept {
        return code > 1 ? 2 : static_cast<int>(code);
    }

    static const Lock* FindLock(const Locks& locks, const std::string& key) {
        const auto it = locks.find(key);
        return it == locks.end() ? nullptr : &it->second;
    }

    static void Reserve(Locks& locks,
                        const std::string& key,
                        const api::metadata::MetadataWriteLock& holder,
                        Clock::time_point began) {
        auto [it, inserted] = locks.try_emplace(key);
        if (inserted) {
            it->second = {holder, began + kLockLifetime, 0};
        }
        ++it->second.remaining;
    }

    static void Release(Locks& locks, const std::string& key, std::int64_t requestId) {
        const auto it = locks.find(key);
        // A late completion may arrive after this key has been reserved again.
        if (it != locks.end() && it->second.holder.requestId == requestId &&
            --it->second.remaining == 0) {
            locks.erase(it);
        }
    }

    HistoryEntry* FindStatus(std::int64_t requestId) {
        if (requestId == 0) {
            return nullptr;
        }
        const auto now = Clock::now();
        for (auto& entry : m_history) {
            if (entry.requestId == requestId && now - entry.began < kHistoryLifetime) {
                return &entry;
            }
        }
        return nullptr;
    }

    TimerCallback m_timerCallback = nullptr;
    Locks m_files;
    Locks m_paths;
    std::array<HistoryEntry, 512> m_history{};
    std::size_t m_next = 0;
    UINT_PTR m_timer = 0;
};

// RAII 写锁守卫：供同步写入路径（如 WriteLyricsFile）在持锁后自动释放。
// 未显式调用 Complete() 即因异常或提前返回离开作用域时，自动以 code=2（error/rejected）收尾并释锁。
class ScopedWriteLock {
public:
    ScopedWriteLock(WriteLockRegistry& registry,
                    WriteTarget target,
                    std::int64_t requestId) noexcept
        : m_registry(&registry),
          m_target(std::move(target)),
          m_requestId(requestId) {}

    ~ScopedWriteLock() {
        if (m_active && m_registry) {
            m_registry->Finish(m_target, m_requestId, 2u);
        }
    }

    ScopedWriteLock(const ScopedWriteLock&) = delete;
    ScopedWriteLock& operator=(const ScopedWriteLock&) = delete;

    void Complete(std::optional<unsigned> code) noexcept {
        if (!m_active || !m_registry) return;
        m_active = false;
        m_registry->Finish(m_target, m_requestId, code);
    }

private:
    WriteLockRegistry* m_registry = nullptr;
    WriteTarget m_target;
    std::int64_t m_requestId = 0;
    bool m_active = true;
};

}  // namespace api::write_lock
