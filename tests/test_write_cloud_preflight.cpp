// test_write_cloud_preflight.cpp - 零水合写前云状态预检、三属性位对齐与真写门禁单测
#include "pch.h"
#include "compat/fb2k_types.h"  // console:: stub: ApiResult.h / MetadataSchema.h pull in ErrorEnvelope.h
#include "api/CloudState.h"
#include "api/WriteCloudPreflight.h"
#include "api/generated/MetadataSchema.h"

#include <map>
#include <string>
#include <vector>

namespace {

using namespace api::write_cloud_preflight;
namespace md = api::metadata;
using nlohmann::json;

}  // namespace

TEST(WriteCloudPreflight, CloudStateAlignsAllThreeHydrationFlags) {
    EXPECT_TRUE(cloud_state::NeedsHydration(FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS));
    EXPECT_TRUE(cloud_state::NeedsHydration(FILE_ATTRIBUTE_RECALL_ON_OPEN));
    EXPECT_TRUE(cloud_state::NeedsHydration(FILE_ATTRIBUTE_OFFLINE));
    EXPECT_FALSE(cloud_state::NeedsHydration(FILE_ATTRIBUTE_ARCHIVE));
    EXPECT_FALSE(cloud_state::NeedsHydration(FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_REPARSE_POINT));

    const auto recallData = cloud_state::Classify(true, FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS);
    EXPECT_TRUE(recallData.exists);
    EXPECT_TRUE(recallData.placeholder);
    EXPECT_FALSE(recallData.local);

    const auto recallOpen = cloud_state::Classify(true, FILE_ATTRIBUTE_RECALL_ON_OPEN);
    EXPECT_TRUE(recallOpen.exists);
    EXPECT_TRUE(recallOpen.placeholder);
    EXPECT_FALSE(recallOpen.local);

    const auto offline = cloud_state::Classify(true, FILE_ATTRIBUTE_OFFLINE);
    EXPECT_TRUE(offline.exists);
    EXPECT_TRUE(offline.placeholder);
    EXPECT_FALSE(offline.local);

    const auto hydrated = cloud_state::Classify(true, FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_REPARSE_POINT);
    EXPECT_TRUE(hydrated.exists);
    EXPECT_FALSE(hydrated.placeholder);
    EXPECT_TRUE(hydrated.local);

    const auto missing = cloud_state::Classify(false, FILE_ATTRIBUTE_OFFLINE);
    EXPECT_FALSE(missing.exists);
    EXPECT_FALSE(missing.placeholder);
    EXPECT_FALSE(missing.local);
    EXPECT_EQ(missing.attrs, 0u);
}

TEST(WriteCloudPreflight, StripSubsongSuffixHandlesPipeAndTrailingHash) {
    EXPECT_EQ(StripSubsongSuffix(R"(D:\Music\disc.cue|subsong:3)"), R"(D:\Music\disc.cue)");
    EXPECT_EQ(StripSubsongSuffix(R"(D:\Music\disc.cue#12)"), R"(D:\Music\disc.cue)");
    EXPECT_EQ(StripSubsongSuffix(R"(D:\Music\Track #1.flac)"), R"(D:\Music\Track #1.flac)");
    EXPECT_EQ(StripSubsongSuffix(R"(file://D:\Music\a.flac|subsong:0)"), R"(file://D:\Music\a.flac)");
}

TEST(WriteCloudPreflight, DeduplicatesCueAndEquivalentPathsWithoutDoubleCountingBytes) {
    const std::vector<PreflightInput> inputs{
        {R"(D:\OneDrive\Album\disc.cue|subsong:1)", ""},
        {R"(file://D:/OneDrive/Album/disc.cue|subsong:2)", ""},
        {R"(d:\onedrive\album\disc.cue#3)", ""},
        {R"(D:\Local\song.flac)", ""},
        {R"(http://example.com/stream.mp3)", ""},
        {R"(D:\Missing\gone.flac)", ""},
    };

    int probeCalls = 0;
    const auto fakeProbe = [&](const std::string& localPath) -> FileProbeResult {
        ++probeCalls;
        const std::string key = NormalizePhysicalKey(localPath);
        if (key == NormalizePhysicalKey(R"(D:\OneDrive\Album\disc.cue)")) {
            return {ProbeStatus::ToHydrate, FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS, 50000000};
        }
        if (key == NormalizePhysicalKey(R"(D:\Local\song.flac)")) {
            return {ProbeStatus::Local, FILE_ATTRIBUTE_ARCHIVE, std::nullopt};
        }
        return {ProbeStatus::Unknown, 0, std::nullopt};
    };

    const PreflightSummary summary = Evaluate(inputs, fakeProbe);
    EXPECT_EQ(summary.trackCount, 6);
    EXPECT_EQ(summary.fileCount, 4);        // disc.cue (3 tracks deduped) + song.flac + stream.mp3 + gone.flac
    EXPECT_EQ(probeCalls, 3);               // non-local stream.mp3 is never probed
    EXPECT_EQ(summary.estimatedBytes, 50000000);  // counted once for disc.cue, never 3x
    EXPECT_EQ(summary.unknown, 2);          // stream.mp3 + gone.flac
    EXPECT_EQ(summary.toHydrateTotal, 1);
    EXPECT_FALSE(summary.truncated);
    ASSERT_EQ(summary.toHydrate.size(), 1u);
    EXPECT_EQ(summary.toHydrate[0].path, R"(D:\OneDrive\Album\disc.cue|subsong:1)");
    EXPECT_EQ(summary.toHydrate[0].filePath, R"(D:\OneDrive\Album\disc.cue)");
    EXPECT_EQ(summary.toHydrate[0].trackCount, 3);
    ASSERT_TRUE(summary.toHydrate[0].estimatedBytes.has_value());
    EXPECT_EQ(*summary.toHydrate[0].estimatedBytes, 50000000);
    EXPECT_EQ(summary.toHydrate[0].attrs, static_cast<std::uint32_t>(FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS));
}

TEST(WriteCloudPreflight, TruncatesToHydrateListWhileKeepingTotalAndBytes) {
    const std::vector<PreflightInput> inputs{
        {R"(D:\Cloud\01.flac)", ""},
        {R"(D:\Cloud\02.flac)", ""},
        {R"(D:\Cloud\03.flac)", ""},
        {R"(D:\Cloud\04.flac)", ""},
    };

    const auto fakeProbe = [](const std::string&) -> FileProbeResult {
        return {ProbeStatus::ToHydrate, FILE_ATTRIBUTE_OFFLINE, 1000};
    };

    const PreflightSummary summary = Evaluate(inputs, fakeProbe, /*maxToHydrateItems=*/2);
    EXPECT_EQ(summary.trackCount, 4);
    EXPECT_EQ(summary.fileCount, 4);
    EXPECT_EQ(summary.toHydrateTotal, 4);
    EXPECT_EQ(summary.estimatedBytes, 4000);
    EXPECT_TRUE(summary.truncated);
    ASSERT_EQ(summary.toHydrate.size(), 2u);
    EXPECT_EQ(summary.toHydrate[0].path, R"(D:\Cloud\01.flac)");
    EXPECT_EQ(summary.toHydrate[1].path, R"(D:\Cloud\02.flac)");
}

TEST(WriteCloudPreflight, GateRejectsOnPreDispatchToctouTransitionAndAllowsWhenOptedIn) {
    const std::vector<PreflightInput> batch{
        {R"(D:\Cloud\a.flac)", ""},
        {R"(D:\Cloud\b.flac)", ""},
    };

    // 首次预检：均在本地，门禁放行。
    const auto localProbe = [](const std::string&) -> FileProbeResult {
        return {ProbeStatus::Local, FILE_ATTRIBUTE_ARCHIVE, std::nullopt};
    };
    EXPECT_FALSE(CheckWriteGate(batch, /*allowHydration=*/false, "preflight", localProbe).has_value());

    // 派发前 TOCTOU 复检：b.flac 变为需水合（RECALL_ON_OPEN）⇒ allowHydration=false 整批拒绝。
    const auto toctouProbe = [](const std::string& path) -> FileProbeResult {
        if (NormalizePhysicalKey(path) == NormalizePhysicalKey(R"(D:\Cloud\b.flac)")) {
            return {ProbeStatus::ToHydrate, FILE_ATTRIBUTE_RECALL_ON_OPEN, 2048};
        }
        return {ProbeStatus::Local, FILE_ATTRIBUTE_ARCHIVE, std::nullopt};
    };
    const auto refusal = CheckWriteGate(batch, /*allowHydration=*/false, "pre-dispatch", toctouProbe);
    ASSERT_TRUE(refusal.has_value());
    EXPECT_EQ(refusal->code, std::string(ApiErrorCode::CLOUD_HYDRATION_REQUIRED));

    const json envelope = api::results::FailureToJson(*refusal);
    EXPECT_FALSE(envelope["success"].get<bool>());
    EXPECT_EQ(envelope["code"], "CLOUD_HYDRATION_REQUIRED");
    EXPECT_EQ(envelope["details"]["stage"], "pre-dispatch");
    EXPECT_EQ(envelope["details"]["trackCount"], 2);
    EXPECT_EQ(envelope["details"]["fileCount"], 2);
    EXPECT_EQ(envelope["details"]["toHydrateTotal"], 1);
    EXPECT_EQ(envelope["details"]["estimatedBytes"], 2048);
    EXPECT_FALSE(envelope["details"]["truncated"].get<bool>());
    ASSERT_EQ(envelope["details"]["toHydrate"].size(), 1u);
    EXPECT_EQ(envelope["details"]["toHydrate"][0]["path"], R"(D:\Cloud\b.flac)");
    EXPECT_EQ(envelope["details"]["toHydrate"][0]["attrs"],
              static_cast<std::int64_t>(FILE_ATTRIBUTE_RECALL_ON_OPEN));

    // allowHydration=true 时门禁不拦截（甚至不触发探针）。
    int called = 0;
    const auto countingProbe = [&](const std::string&) -> FileProbeResult {
        ++called;
        return {ProbeStatus::ToHydrate, FILE_ATTRIBUTE_OFFLINE, 4096};
    };
    EXPECT_FALSE(CheckWriteGate(batch, /*allowHydration=*/true, "pre-dispatch", countingProbe).has_value());
    EXPECT_EQ(called, 0);
}

TEST(WriteCloudPreflight, SchemaParamsDefaultSafelyOnHost) {
    md::WriteParams writeParams;
    std::string error;
    ASSERT_TRUE(FromJson(json{{"path", R"(D:\a.flac)"}, {"tags", {{"TITLE", "A"}}}}, writeParams, error)) << error;
    EXPECT_FALSE(writeParams.dryRun);
    EXPECT_FALSE(writeParams.allowHydration.has_value());
    EXPECT_FALSE(writeParams.allowHydration.value_or(false));

    md::WriteBatchParams batchParams;
    ASSERT_TRUE(FromJson(
        json{{"items", json::array({{{"path", R"(D:\a.flac)"}, {"tags", {{"TITLE", "A"}}}}})},
             {"dryRun", true},
             {"allowHydration", true}},
        batchParams, error)) << error;
    EXPECT_TRUE(batchParams.dryRun);
    ASSERT_TRUE(batchParams.allowHydration.has_value());
    EXPECT_TRUE(*batchParams.allowHydration);
}
