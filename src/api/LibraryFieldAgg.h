#pragma once
// ============================================
// LibraryFieldAgg.h - 媒体库字段聚合纯逻辑（零 SDK 依赖）
// ============================================
//
// 纯聚合核心与 metadb_handle / file_info 解耦，全部逻辑可在 tests 工程离线单测。
// 生产路径在 LibraryApi.cpp 的 AggregateLibraryField 中严格通过双参
// item->get_info_ref(infoContainer) 且校验 !infoContainer->isInfoPartial()
// 读取宿主内存 / 本机 metadb.sqlite 缓存，零文件读取、零云盘水合。
//
// 语义约束：
// - 曲内多值去重：按 MetaValues（DedupPreservingOrder）语义丢弃空值并曲内去重；
//   指定 separator 时先按分隔符切分并裁剪每段首尾 ASCII 空格/制表符，再做曲内去重，
//   保证单轨重复值（如 MOOD=["A","A"] 或 "A; A"）不会虚增 trackCount。
// - missing 与 unknown 严格分离：
//   * 缓存完整且去重后无非空值 -> missing
//   * 句柄无效、缓存未命中（get_info_ref 返回 false）或 partial（isInfoPartial()）-> unknown
// - 计数守恒：total == counted + missing + unknown。
// - 排序稳定：按 trackCount 降序，同计数按 value 字典序升序；超过 limit 时截断并置 truncated=true。

#include "api/MetaValueOps.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace api::library_field_agg {

enum class TrackInfoState {
    Cached,   // metadb 缓存命中且完整（get_info_ref(info) == true && !isInfoPartial()）
    Unknown,  // 句柄无效、缓存未命中或仅有 partial 信息，不可判定
};

struct ValueBucket {
    std::string value;
    std::int64_t trackCount = 0;
};

struct FieldAggregationSummary {
    std::int64_t total = 0;          // 参与统计曲目总数（counted + missing + unknown）
    std::int64_t counted = 0;        // 缓存完整且至少有一个非空值的曲目数
    std::int64_t missing = 0;        // 缓存完整且确认无非空值的曲目数
    std::int64_t unknown = 0;        // 缓存未命中/不完整/句柄无效，不可判定的曲目数
    std::int64_t distinctTotal = 0;  // 截断前的不同取值总数（供 library.getFieldValues 复用）
    std::vector<ValueBucket> values; // 按 trackCount 降序、value 升序排列，已按 limit 截断
    bool truncated = false;          // distinctTotal > limit 时为 true
};

// 按 MetaValues 语义规范化单轨某字段的值列表：
// - separator 为空：直接走 DedupPreservingOrder（丢空串、曲内保序去重）。
// - separator 非空：按 separator 拆分并裁剪每段首尾 ASCII 空格/制表符，丢空段后再曲内去重。
inline std::vector<std::string> ExtractTrackFieldValues(
    std::vector<std::string> rawValues,
    const std::string& separator) {
    if (separator.empty()) {
        return DedupPreservingOrder(std::move(rawValues));
    }

    std::vector<std::string> tokens;
    for (const auto& strVal : rawValues) {
        if (strVal.empty()) continue;
        size_t start = 0;
        while (start < strVal.size()) {
            size_t pos = strVal.find(separator, start);
            if (pos == std::string::npos) pos = strVal.size();
            size_t begin = start;
            size_t end = pos;
            while (begin < end && (strVal[begin] == ' ' || strVal[begin] == '\t')) ++begin;
            while (end > begin && (strVal[end - 1] == ' ' || strVal[end - 1] == '\t')) --end;
            if (end > begin) {
                tokens.push_back(strVal.substr(begin, end - begin));
            }
            if (pos == strVal.size()) break;
            start = pos + separator.size();
        }
    }
    return DedupPreservingOrder(std::move(tokens));
}

class FieldAggregator {
public:
    explicit FieldAggregator(std::string separator = {})
        : separator_(std::move(separator)) {}

    void AddUnknown() {
        ++total_;
        ++unknown_;
    }

    void AddCachedTrack(std::vector<std::string> rawValues) {
        ++total_;
        const std::vector<std::string> uniqueValues =
            ExtractTrackFieldValues(std::move(rawValues), separator_);
        if (uniqueValues.empty()) {
            ++missing_;
            return;
        }
        ++counted_;
        for (const auto& value : uniqueValues) {
            ++valueCounts_[value];
        }
    }

    void AddTrack(TrackInfoState state, std::vector<std::string> rawValues = {}) {
        if (state != TrackInfoState::Cached) {
            AddUnknown();
            return;
        }
        AddCachedTrack(std::move(rawValues));
    }

    FieldAggregationSummary Finalize(size_t limit) const {
        FieldAggregationSummary summary;
        summary.total = total_;
        summary.counted = counted_;
        summary.missing = missing_;
        summary.unknown = unknown_;
        summary.distinctTotal = static_cast<std::int64_t>(valueCounts_.size());

        std::vector<ValueBucket> sorted;
        sorted.reserve(valueCounts_.size());
        for (const auto& [val, count] : valueCounts_) {
            sorted.push_back(ValueBucket{val, count});
        }
        std::sort(sorted.begin(), sorted.end(),
                  [](const ValueBucket& a, const ValueBucket& b) {
                      if (a.trackCount != b.trackCount) {
                          return a.trackCount > b.trackCount;
                      }
                      return a.value < b.value;
                  });

        if (sorted.size() > limit) {
            summary.truncated = true;
            sorted.resize(limit);
        }
        summary.values = std::move(sorted);
        return summary;
    }

private:
    std::string separator_;
    std::int64_t total_ = 0;
    std::int64_t counted_ = 0;
    std::int64_t missing_ = 0;
    std::int64_t unknown_ = 0;
    std::map<std::string, std::int64_t> valueCounts_;
};

// 通用遍历框架：readCachedValues(index, outValues) 返回 true 表示该轨缓存完整可读
// （outValues 可为空，表示确认 missing），返回 false 表示缓存缺失/不完整/无效（记入 unknown）。
template <typename ReadCachedValuesFn>
FieldAggregationSummary AggregateTracks(
    size_t count,
    ReadCachedValuesFn&& readCachedValues,
    const std::string& separator,
    size_t limit) {
    FieldAggregator aggregator(separator);
    std::vector<std::string> rawValues;
    for (size_t i = 0; i < count; ++i) {
        rawValues.clear();
        if (!readCachedValues(i, rawValues)) {
            aggregator.AddUnknown();
            continue;
        }
        aggregator.AddCachedTrack(std::move(rawValues));
    }
    return aggregator.Finalize(limit);
}

}  // namespace api::library_field_agg
