// test_library_field_agg.cpp - 零水合媒体库字段聚合（曲内去重、missing/unknown 分离、截断、Schema）单测
#include "pch.h"
#include "compat/fb2k_types.h"
#include "api/LibraryFieldAgg.h"
#include "api/generated/LibrarySchema.h"

#include <string>
#include <vector>

namespace library_field_agg_test {

using namespace api::library_field_agg;
namespace lb = api::library;
using nlohmann::json;

TEST(LibraryFieldAgg, DeduplicatesDuplicateValuesWithinSameTrack) {
    // 硬约束 3：MOOD=["A","A"] 不得让 trackCount 虚高，按 MetaValues 语义曲内去重
    FieldAggregator agg;
    agg.AddCachedTrack({"A", "A"});
    agg.AddCachedTrack({"A", "B", "A"});
    agg.AddCachedTrack({"B", "", "B"});

    const FieldAggregationSummary summary = agg.Finalize(200);
    EXPECT_EQ(summary.total, 3);
    EXPECT_EQ(summary.counted, 3);
    EXPECT_EQ(summary.missing, 0);
    EXPECT_EQ(summary.unknown, 0);
    EXPECT_EQ(summary.distinctTotal, 2);
    EXPECT_FALSE(summary.truncated);
    ASSERT_EQ(summary.values.size(), 2u);
    EXPECT_EQ(summary.values[0].value, "A");
    EXPECT_EQ(summary.values[0].trackCount, 2);
    EXPECT_EQ(summary.values[1].value, "B");
    EXPECT_EQ(summary.values[1].trackCount, 2);
}

TEST(LibraryFieldAgg, SplitsBySeparatorTrimsAndDeduplicatesWithinTrack) {
    FieldAggregator agg(";");
    agg.AddCachedTrack({"Chill; Ambient", " Ambient ; Chill "});
    agg.AddCachedTrack({"Chill;  ; Focus"});
    agg.AddCachedTrack({" ; \t ; "});  // 拆分裁剪后无非空值 -> missing

    const FieldAggregationSummary summary = agg.Finalize(200);
    EXPECT_EQ(summary.total, 3);
    EXPECT_EQ(summary.counted, 2);
    EXPECT_EQ(summary.missing, 1);
    EXPECT_EQ(summary.unknown, 0);
    EXPECT_EQ(summary.distinctTotal, 3);
    EXPECT_FALSE(summary.truncated);
    ASSERT_EQ(summary.values.size(), 3u);
    EXPECT_EQ(summary.values[0].value, "Chill");
    EXPECT_EQ(summary.values[0].trackCount, 2);
    EXPECT_EQ(summary.values[1].value, "Ambient");
    EXPECT_EQ(summary.values[1].trackCount, 1);
    EXPECT_EQ(summary.values[2].value, "Focus");
    EXPECT_EQ(summary.values[2].trackCount, 1);
}

TEST(LibraryFieldAgg, SeparatesMissingFromUnknownWithoutHydration) {
    // 硬约束 4：无缓存 / partial / 句柄无效一律计入 unknown，不得混入 missing
    struct FakeItem {
        bool valid;
        bool hasCachedInfo;
        bool partial;
        std::vector<std::string> tags;
    };

    const std::vector<FakeItem> items{
        {true, true, false, {"Rock"}},        // counted
        {true, true, false, {}},              // cached & absent -> missing
        {true, true, false, {"", ""}},        // cached & empty values -> missing
        {true, false, false, {"ShouldSkip"}}, // get_info_ref(info) == false -> unknown
        {true, true, true, {"PartialOnly"}},  // isInfoPartial() == true -> unknown
        {false, false, false, {}},            // invalid handle -> unknown
    };

    const FieldAggregationSummary summary = AggregateTracks(
        items.size(),
        [&](size_t index, std::vector<std::string>& outValues) -> bool {
            const auto& item = items[index];
            if (!item.valid || !item.hasCachedInfo || item.partial) {
                return false;
            }
            outValues = item.tags;
            return true;
        },
        "", 200);

    EXPECT_EQ(summary.total, 6);
    EXPECT_EQ(summary.counted, 1);
    EXPECT_EQ(summary.missing, 2);
    EXPECT_EQ(summary.unknown, 3);
    EXPECT_EQ(summary.total, summary.counted + summary.missing + summary.unknown);
    EXPECT_EQ(summary.distinctTotal, 1);
    EXPECT_FALSE(summary.truncated);
    ASSERT_EQ(summary.values.size(), 1u);
    EXPECT_EQ(summary.values[0].value, "Rock");
    EXPECT_EQ(summary.values[0].trackCount, 1);
}

TEST(LibraryFieldAgg, SortsDescendingByCountWithDeterministicTieBreakerAndCaseSensitivity) {
    FieldAggregator agg;
    agg.AddCachedTrack({"rock"});
    agg.AddCachedTrack({"Rock"});
    agg.AddCachedTrack({"Jazz"});
    agg.AddCachedTrack({"Jazz"});
    agg.AddCachedTrack({"Ambient"});

    const FieldAggregationSummary summary = agg.Finalize(200);
    ASSERT_EQ(summary.values.size(), 4u);
    EXPECT_EQ(summary.values[0].value, "Jazz");
    EXPECT_EQ(summary.values[0].trackCount, 2);
    // 计数同为 1 时按字节字典序升序：'A' < 'R' < 'r'
    EXPECT_EQ(summary.values[1].value, "Ambient");
    EXPECT_EQ(summary.values[1].trackCount, 1);
    EXPECT_EQ(summary.values[2].value, "Rock");
    EXPECT_EQ(summary.values[2].trackCount, 1);
    EXPECT_EQ(summary.values[3].value, "rock");
    EXPECT_EQ(summary.values[3].trackCount, 1);
}

TEST(LibraryFieldAgg, TruncatesValuesRespectingLimitAndZeroLimit) {
    FieldAggregator agg;
    agg.AddCachedTrack({"Alpha"});
    agg.AddCachedTrack({"Beta"});
    agg.AddCachedTrack({"Beta"});
    agg.AddCachedTrack({"Gamma"});
    agg.AddCachedTrack({});
    agg.AddUnknown();

    const FieldAggregationSummary cut = agg.Finalize(2);
    EXPECT_EQ(cut.total, 6);
    EXPECT_EQ(cut.counted, 4);
    EXPECT_EQ(cut.missing, 1);
    EXPECT_EQ(cut.unknown, 1);
    EXPECT_EQ(cut.distinctTotal, 3);
    EXPECT_TRUE(cut.truncated);
    ASSERT_EQ(cut.values.size(), 2u);
    EXPECT_EQ(cut.values[0].value, "Beta");
    EXPECT_EQ(cut.values[0].trackCount, 2);
    EXPECT_EQ(cut.values[1].value, "Alpha");
    EXPECT_EQ(cut.values[1].trackCount, 1);

    const FieldAggregationSummary exact = agg.Finalize(3);
    EXPECT_FALSE(exact.truncated);
    EXPECT_EQ(exact.values.size(), 3u);

    const FieldAggregationSummary zeroLimit = agg.Finalize(0);
    EXPECT_EQ(zeroLimit.total, 6);
    EXPECT_EQ(zeroLimit.counted, 4);
    EXPECT_EQ(zeroLimit.missing, 1);
    EXPECT_EQ(zeroLimit.unknown, 1);
    EXPECT_TRUE(zeroLimit.truncated);
    EXPECT_TRUE(zeroLimit.values.empty());
}

TEST(LibraryFieldAgg, HandlesEmptyLibraryCleanly) {
    FieldAggregator agg;
    const FieldAggregationSummary summary = agg.Finalize(0);
    EXPECT_EQ(summary.total, 0);
    EXPECT_EQ(summary.counted, 0);
    EXPECT_EQ(summary.missing, 0);
    EXPECT_EQ(summary.unknown, 0);
    EXPECT_EQ(summary.distinctTotal, 0);
    EXPECT_FALSE(summary.truncated);
    EXPECT_TRUE(summary.values.empty());
}

TEST(LibraryFieldAgg, GeneratedSchemaValidatesParamsAndSerializesHydrationNone) {
    lb::CountByFieldParams params;
    std::string error;
    ASSERT_TRUE(lb::FromJson(json{{"field", "mood"}}, params, error)) << error;
    EXPECT_EQ(params.field, "mood");
    EXPECT_EQ(params.separator, "");
    EXPECT_EQ(params.limit, 200);

    // 必填与约束检查
    lb::CountByFieldParams invalid;
    EXPECT_FALSE(lb::FromJson(json::object(), invalid, error));
    EXPECT_FALSE(lb::FromJson(json{{"field", ""}}, invalid, error));
    EXPECT_FALSE(lb::FromJson(json{{"field", "mood"}, {"limit", -1}}, invalid, error));
    EXPECT_FALSE(lb::FromJson(json{{"field", "mood"}, {"extra", true}}, invalid, error));

    lb::CountByFieldResult result;
    result.field = "mood";
    result.total = 10;
    result.counted = 6;
    result.missing = 3;
    result.unknown = 1;
    result.values.push_back(lb::FieldCountEntry{"Chill", 4});
    result.truncated = false;
    result.hydration = "none";

    const json serialized = lb::ToJson(result);
    EXPECT_EQ(serialized["field"], "mood");
    EXPECT_EQ(serialized["total"], 10);
    EXPECT_EQ(serialized["counted"], 6);
    EXPECT_EQ(serialized["missing"], 3);
    EXPECT_EQ(serialized["unknown"], 1);
    EXPECT_FALSE(serialized["truncated"].get<bool>());
    EXPECT_EQ(serialized["hydration"], "none");
    ASSERT_EQ(serialized["values"].size(), 1u);
    EXPECT_EQ(serialized["values"][0]["value"], "Chill");
    EXPECT_EQ(serialized["values"][0]["trackCount"], 4);
}

}  // namespace library_field_agg_test
