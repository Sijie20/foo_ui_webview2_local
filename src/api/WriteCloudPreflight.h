#pragma once
// ============================================================
// WriteCloudPreflight.h — 零水合写前云状态预检与真写门禁（SDK-free）
// ============================================================
//
// 复用 api/CloudState.h 的三属性位判据与 utils/SlowMediaPath.h 的路径解包/网络盘
// 判定，仅依赖 Win32 文件属性元数据（GetFileAttributesW / GetFileAttributesExW），
// 严禁打开或读取任何文件内容，防止对 OneDrive 云端占位文件误触发上下行水合。
//
// 本头不依赖 foobar2000 SDK：供 metadata.write / metadata.writeBatch 及后续
// lyrics.save 复用，亦可在 gtest 中注入虚拟属性探针直接测试。
//
// 包含要求：须在 pch.h（已引入 Windows.h）之后包含；测试工程须先包含 compat/fb2k_types.h。
// ============================================================

#include "api/ApiResult.h"
#include "api/CloudState.h"
#include "api/ErrorEnvelope.h"
#include "utils/SlowMediaPath.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace api::write_cloud_preflight {

static_assert(
    cloud_state::kFileAttributeHydrationMask ==
        (static_cast<std::uint32_t>(FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS) |
         static_cast<std::uint32_t>(FILE_ATTRIBUTE_RECALL_ON_OPEN) |
         static_cast<std::uint32_t>(FILE_ATTRIBUTE_OFFLINE)),
    "cloud_state hydration attribute mask must match Win32 recall/offline flags");

// 预检回执与门禁错误中 `toHydrate` 清单的默认截断上限，避免大库批量回执爆量。
inline constexpr std::size_t kDefaultMaxToHydrateItems = 50;

enum class ProbeStatus {
    Local = 0,      // 属性可读且三水合标志均未置位
    ToHydrate = 1,  // 属性可读且命中三水合标志之一
    Unknown = 2,    // 非本地路径、网络共享未探测、或 GetFileAttributesW 失败
};

struct FileProbeResult {
    ProbeStatus status = ProbeStatus::Unknown;
    std::uint32_t attrs = 0;
    std::optional<std::int64_t> estimatedBytes;
};

struct PreflightInput {
    // 调用方传入的原始曲目路径（可能含 file://、|subsong:N、#N）。
    std::string requestedPath;
    // 可选：调用方（如 via SubsongUtils::TryResolveNativeMediaPath）已解析好的原生路径。
    // 为空时回退到 slow_media_path::LocalFilePath(StripSubsongSuffix(requestedPath))。
    std::string resolvedNativePath;
};

struct HydrationItem {
    std::string path;
    std::string filePath;
    std::int64_t trackCount = 0;
    std::optional<std::int64_t> estimatedBytes;
    std::uint32_t attrs = 0;
};

struct PreflightSummary {
    std::int64_t trackCount = 0;
    std::int64_t fileCount = 0;
    std::int64_t estimatedBytes = 0;
    std::int64_t unknown = 0;
    std::int64_t toHydrateTotal = 0;
    bool truncated = false;
    std::vector<HydrationItem> toHydrate;

    bool RequiresHydration() const noexcept { return toHydrateTotal > 0; }
};

// 剥离 `|subsong:N` 与尾部 `#<digits>` 子曲目后缀（与 MetadataApi::ParseSubsongIndex 对齐）。
inline std::string StripSubsongSuffix(std::string_view path) {
    const std::size_t pipePos = path.find("|subsong:");
    if (pipePos != std::string_view::npos) {
        return std::string(path.substr(0, pipePos));
    }
    const std::size_t hashPos = path.rfind('#');
    if (hashPos != std::string_view::npos && hashPos + 1 < path.size()) {
        const std::string_view suffix = path.substr(hashPos + 1);
        const bool allDigits = !suffix.empty() && std::all_of(
            suffix.begin(), suffix.end(),
            [](unsigned char c) { return c >= '0' && c <= '9'; });
        if (allDigits) {
            return std::string(path.substr(0, hashPos));
        }
    }
    return std::string(path);
}

inline std::wstring Utf8ToWideInline(std::string_view utf8) {
    if (utf8.empty()) return {};
    const int length = ::MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (length <= 0) return {};
    std::wstring wide(static_cast<std::size_t>(length), L'\0');
    ::MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), length);
    return wide;
}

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

// 仅做纯字符串词法规范化与大小写折叠，用于去重物理文件，绝不调用 CreateFileW 或读取磁盘。
inline std::string NormalizePhysicalKey(std::string_view physicalPath) {
    std::wstring wide = Utf8ToWideInline(physicalPath);
    if (wide.empty()) return std::string(physicalPath);
    wide = std::filesystem::path(wide).lexically_normal().make_preferred().native();
    if (!wide.empty()) {
        ::CharLowerBuffW(wide.data(), static_cast<DWORD>(wide.size()));
    }
    return WideToUtf8Inline(wide);
}

// 解析出底层物理文件路径（用于属性查询）；无法落到本地/共享文件路径时返回空串。
inline std::string ResolvePhysicalPath(const PreflightInput& input) {
    if (!input.resolvedNativePath.empty()) {
        return StripSubsongSuffix(input.resolvedNativePath);
    }
    const std::string clean = StripSubsongSuffix(input.requestedPath);
    return slow_media_path::LocalFilePath(clean);
}

// 零水合 Win32 文件属性探测：仅调用 GetFileAttributesW（需水合时辅以 GetFileAttributesExW
// 仅读逻辑大小元数据），不打开文件数据流、不读取任何文件内容。
// 网络路径（UNC / 映射网络盘）按 SlowMediaPath 规则跳过探测并报 Unknown，避免主线程卡死。
inline FileProbeResult ProbeWin32Attributes(const std::string& localPath) {
    FileProbeResult result;
    if (localPath.empty() || slow_media_path::IsNetworkPath(localPath)) {
        return result;
    }

    const std::wstring wide = Utf8ToWideInline(localPath);
    if (wide.empty()) {
        return result;
    }

    const DWORD attrs = ::GetFileAttributesW(wide.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        return result;
    }

    const cloud_state::PathState classified =
        cloud_state::Classify(true, static_cast<std::uint32_t>(attrs));
    result.attrs = classified.attrs;
    if (!classified.placeholder) {
        result.status = ProbeStatus::Local;
        return result;
    }

    result.status = ProbeStatus::ToHydrate;
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (::GetFileAttributesExW(wide.c_str(), GetFileExInfoStandard, &fad) &&
        (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        const std::uint64_t size =
            (static_cast<std::uint64_t>(fad.nFileSizeHigh) << 32) |
            static_cast<std::uint64_t>(fad.nFileSizeLow);
        constexpr std::uint64_t kMaxInt64 =
            static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)());
        if (size <= kMaxInt64) {
            result.estimatedBytes = static_cast<std::int64_t>(size);
        }
    }
    return result;
}

// 对一批待写曲目做去重物理文件预检。`probe` 签名：`FileProbeResult(const std::string& localPath)`。
template <class ProbeFn>
PreflightSummary Evaluate(std::span<const PreflightInput> inputs,
                          ProbeFn&& probe,
                          std::size_t maxToHydrateItems = kDefaultMaxToHydrateItems) {
    PreflightSummary summary;
    summary.trackCount = static_cast<std::int64_t>(inputs.size());

    struct UniqueFile {
        std::string firstRequestedPath;
        std::string physicalPath;
        std::int64_t trackCount = 0;
        bool resolvedLocal = false;
    };

    std::unordered_map<std::string, std::size_t> keyToIndex;
    keyToIndex.reserve(inputs.size());
    std::vector<UniqueFile> uniqueFiles;
    uniqueFiles.reserve(inputs.size());

    for (const PreflightInput& input : inputs) {
        std::string physical = ResolvePhysicalPath(input);
        const bool resolvedLocal = !physical.empty();
        const std::string dedupKey = resolvedLocal
            ? "local:" + NormalizePhysicalKey(physical)
            : "raw:" + StripSubsongSuffix(input.requestedPath);

        const auto it = keyToIndex.find(dedupKey);
        if (it != keyToIndex.end()) {
            ++uniqueFiles[it->second].trackCount;
        } else {
            keyToIndex.emplace(dedupKey, uniqueFiles.size());
            uniqueFiles.push_back(UniqueFile{
                input.requestedPath,
                std::move(physical),
                1,
                resolvedLocal,
            });
        }
    }

    summary.fileCount = static_cast<std::int64_t>(uniqueFiles.size());

    constexpr std::int64_t kMaxBytes = (std::numeric_limits<std::int64_t>::max)();
    for (const UniqueFile& file : uniqueFiles) {
        if (!file.resolvedLocal) {
            ++summary.unknown;
            continue;
        }

        const FileProbeResult probed = probe(file.physicalPath);
        switch (probed.status) {
            case ProbeStatus::Local:
                break;
            case ProbeStatus::Unknown:
                ++summary.unknown;
                break;
            case ProbeStatus::ToHydrate:
                ++summary.toHydrateTotal;
                if (probed.estimatedBytes && *probed.estimatedBytes > 0) {
                    if (summary.estimatedBytes > kMaxBytes - *probed.estimatedBytes) {
                        summary.estimatedBytes = kMaxBytes;
                    } else {
                        summary.estimatedBytes += *probed.estimatedBytes;
                    }
                }
                if (summary.toHydrate.size() < maxToHydrateItems) {
                    summary.toHydrate.push_back(HydrationItem{
                        file.firstRequestedPath,
                        file.physicalPath,
                        file.trackCount,
                        probed.estimatedBytes,
                        probed.attrs,
                    });
                } else {
                    summary.truncated = true;
                }
                break;
        }
    }

    return summary;
}

inline PreflightSummary EvaluateWin32(
    std::span<const PreflightInput> inputs,
    std::size_t maxToHydrateItems = kDefaultMaxToHydrateItems) {
    return Evaluate(inputs, &ProbeWin32Attributes, maxToHydrateItems);
}

// 结构化门禁错误 `details` 载荷，与 dryRun 预检汇总字段保持一致并附带触发阶段 `stage`。
inline nlohmann::json DetailsJson(const PreflightSummary& summary, std::string_view stage) {
    nlohmann::json items = nlohmann::json::array();
    for (const HydrationItem& item : summary.toHydrate) {
        nlohmann::json entry{
            {"path", item.path},
            {"filePath", item.filePath},
            {"trackCount", item.trackCount},
            {"attrs", static_cast<std::int64_t>(item.attrs)},
        };
        if (item.estimatedBytes) {
            entry["estimatedBytes"] = *item.estimatedBytes;
        }
        items.push_back(std::move(entry));
    }
    return nlohmann::json{
        {"stage", std::string(stage)},
        {"trackCount", summary.trackCount},
        {"fileCount", summary.fileCount},
        {"estimatedBytes", summary.estimatedBytes},
        {"unknown", summary.unknown},
        {"toHydrateTotal", summary.toHydrateTotal},
        {"truncated", summary.truncated},
        {"toHydrate", std::move(items)},
    };
}

inline api::Failure HydrationRefusal(const PreflightSummary& summary, std::string_view stage) {
    const std::string message =
        summary.toHydrateTotal == 1
            ? "Target file is a cloud placeholder and requires hydration; pass allowHydration: true to proceed"
            : std::to_string(summary.toHydrateTotal) +
                  " target files are cloud placeholders and require hydration; pass allowHydration: true to proceed";
    return api::Fail(message, ApiErrorCode::CLOUD_HYDRATION_REQUIRED,
                     {{"details", DetailsJson(summary, stage)}});
}

// 真写门禁：allowHydration=true 直接放行；false 时执行属性判定，命中任意需水合文件则整批拒绝。
template <class ProbeFn>
std::optional<api::Failure> CheckWriteGate(
    std::span<const PreflightInput> inputs,
    bool allowHydration,
    std::string_view stage,
    ProbeFn&& probe,
    std::size_t maxToHydrateItems = kDefaultMaxToHydrateItems) {
    if (allowHydration) {
        return std::nullopt;
    }
    const PreflightSummary summary =
        Evaluate(inputs, std::forward<ProbeFn>(probe), maxToHydrateItems);
    if (!summary.RequiresHydration()) {
        return std::nullopt;
    }
    return HydrationRefusal(summary, stage);
}

inline std::optional<api::Failure> CheckWriteGateWin32(
    std::span<const PreflightInput> inputs,
    bool allowHydration,
    std::string_view stage,
    std::size_t maxToHydrateItems = kDefaultMaxToHydrateItems) {
    return CheckWriteGate(inputs, allowHydration, stage, &ProbeWin32Attributes, maxToHydrateItems);
}

}  // namespace api::write_cloud_preflight
