// test_lyrics_write_guard.cpp - 歌词外挂写锁（共用 WriteLockRegistry）、零水合防偷跑门禁与 Schema 单测
#include "pch.h"
#include "compat/fb2k_types.h"  // console:: stub: ApiResult.h / Schema headers pull in ErrorEnvelope.h
#include "api/LyricsFilePolicy.h"
#include "api/WriteCloudPreflight.h"
#include "api/WriteLockRegistry.h"
#include "api/generated/LyricsSchema.h"

#include <array>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace api::write_lock;
using namespace api::write_cloud_preflight;
namespace lyrics = api::lyrics;
using nlohmann::json;

WriteTarget MakeSyntheticTarget(const std::string& path, const std::string& canonicalKey, int subsong = 0) {
    WriteTarget t;
    t.path = path;
    t.handlePath = path;
    t.subsong = subsong;
    t.key = canonicalKey;
    t.canonicalKey = canonicalKey;
    return t;
}

}  // namespace

TEST(LyricsWriteGuard, SharedWriteLockRegistryRejectsConcurrentSidecarWriteAndRecordsStatus) {
    WriteLockRegistry registry;
    const WriteTarget lrcTarget = MakeSyntheticTarget(
        R"(D:\Music\song.lrc)", R"(path:d:\music\song.lrc)");
    const std::array<const WriteTarget*, 1> targets{&lrcTarget};

    // 首次加锁成功，活跃锁视图可见，且状态为 pending。
    const json firstBusy = registry.Begin(/*requestId=*/101, targets, /*batch=*/false);
    EXPECT_TRUE(firstBusy.empty());

    {
        const auto locks = registry.List();
        ASSERT_EQ(locks.locks.size(), 1u);
        EXPECT_EQ(locks.locks[0].requestId, 101);
        EXPECT_EQ(locks.locks[0].path, R"(D:\Music\song.lrc)");

        const auto pending = registry.Status(101);
        EXPECT_EQ(pending.phase, "pending");
        EXPECT_EQ(pending.requestId, 101);

        // 同一外挂文件的并发写入被拒绝并返回持锁者 holder。
        const json secondBusy = registry.Begin(/*requestId=*/102, targets, /*batch=*/false);
        ASSERT_EQ(secondBusy.size(), 1u);
        EXPECT_EQ(secondBusy[0]["path"], R"(D:\Music\song.lrc)");
        EXPECT_EQ(secondBusy[0]["holder"]["requestId"], 101);
    }

    // 正常完成：释锁并记录 applied / code=0 / status=success，可供 metadata.writeStatus 轮询。
    {
        ScopedWriteLock guard(registry, lrcTarget, 101);
        guard.Complete(0u);
    }

    EXPECT_TRUE(registry.List().locks.empty());
    const auto applied = registry.Status(101);
    EXPECT_EQ(applied.phase, "applied");
    ASSERT_TRUE(applied.code.has_value());
    EXPECT_EQ(*applied.code, 0);
    ASSERT_TRUE(applied.status.has_value());
    EXPECT_EQ(*applied.status, "success");

    // 释锁后同一路径可再次加锁。
    const json thirdBusy = registry.Begin(/*requestId=*/103, targets, /*batch=*/false);
    EXPECT_TRUE(thirdBusy.empty());
    registry.Finish(lrcTarget, 103, 0u);
}

TEST(LyricsWriteGuard, ScopedWriteLockReleasesLockOnEarlyReturnAndException) {
    WriteLockRegistry registry;
    const WriteTarget lrcTarget = MakeSyntheticTarget(
        R"(D:\Music\throw.lrc)", R"(path:d:\music\throw.lrc)");
    const std::array<const WriteTarget*, 1> targets{&lrcTarget};

    // 1) 提前返回分支（显式 Complete(2u)）释锁并记为 rejected。
    ASSERT_TRUE(registry.Begin(/*requestId=*/201, targets, /*batch=*/false).empty());
    {
        ScopedWriteLock guard(registry, lrcTarget, 201);
        guard.Complete(2u);
    }
    EXPECT_TRUE(registry.List().locks.empty());
    const auto failedStatus = registry.Status(201);
    EXPECT_EQ(failedStatus.phase, "rejected");
    ASSERT_TRUE(failedStatus.code.has_value());
    EXPECT_EQ(*failedStatus.code, 2);

    // 2) 未调用 Complete 即抛出异常：RAII 析构必须自动释锁并记为 rejected。
    ASSERT_TRUE(registry.Begin(/*requestId=*/202, targets, /*batch=*/false).empty());
    EXPECT_THROW(
        ([&] {
            ScopedWriteLock guard(registry, lrcTarget, 202);
            EXPECT_EQ(registry.List().locks.size(), 1u);
            throw std::runtime_error("disk full");
        })(),
        std::runtime_error);
    EXPECT_TRUE(registry.List().locks.empty());
    const auto unwoundStatus = registry.Status(202);
    EXPECT_EQ(unwoundStatus.phase, "rejected");
    ASSERT_TRUE(unwoundStatus.code.has_value());
    EXPECT_EQ(*unwoundStatus.code, 2);

    // 3) 持锁后 pre-dispatch 门禁拒绝（Complete(std::nullopt)）：释锁且不留脏 pending 记录。
    ASSERT_TRUE(registry.Begin(/*requestId=*/203, targets, /*batch=*/false).empty());
    {
        ScopedWriteLock guard(registry, lrcTarget, 203);
        guard.Complete(std::nullopt);
    }
    EXPECT_TRUE(registry.List().locks.empty());
    EXPECT_EQ(registry.Status(203).phase, "unknown");
}

TEST(LyricsWriteGuard, SharedRegistryCoordinatesMetadataAudioLockAndLyricsSidecarLock) {
    WriteLockRegistry registry;
    const WriteTarget audioTarget = MakeSyntheticTarget(
        R"(D:\Music\album\track.flac)", R"(path:d:\music\album\track.flac)");
    const WriteTarget lrcTarget = MakeSyntheticTarget(
        R"(D:\Music\album\track.lrc)", R"(path:d:\music\album\track.lrc)");

    const std::array<const WriteTarget*, 1> audioTargets{&audioTarget};
    const std::array<const WriteTarget*, 1> lrcTargets{&lrcTarget};

    // target=["all"] 或并存场景：音频锁与外挂 .lrc 锁可在同一注册表并存互不死锁，
    // 且都能被 metadata.writeLocks / metadata.writeStatus 观测到。
    ASSERT_TRUE(registry.Begin(/*requestId=*/301, audioTargets, /*batch=*/false).empty());
    ASSERT_TRUE(registry.Begin(/*requestId=*/302, lrcTargets, /*batch=*/false).empty());
    EXPECT_EQ(registry.List().locks.size(), 2u);

    // 同步完成外挂写入，不影响仍在后台进行的音频标签写锁。
    registry.Finish(lrcTarget, 302, 0u);
    EXPECT_EQ(registry.Status(302).phase, "applied");
    EXPECT_EQ(registry.Status(301).phase, "pending");
    EXPECT_EQ(registry.List().locks.size(), 1u);

    // 音频标签写锁仍阻止另一路音频写入。
    EXPECT_FALSE(registry.Begin(/*requestId=*/303, audioTargets, /*batch=*/false).empty());

    registry.Finish(audioTarget, 301, 0u);
    EXPECT_EQ(registry.Status(301).phase, "applied");
    EXPECT_TRUE(registry.List().locks.empty());
}

TEST(LyricsWriteGuard, AutoFilenameCloudGateRefusesBeforeAnyAudioRead) {
    const std::array<PreflightInput, 1> audioInputs{
        PreflightInput{R"(D:\OneDrive\Album\song.flac)", R"(D:\OneDrive\Album\song.flac)"}};

    int audioReadCalls = 0;
    const auto cloudProbe = [](const std::string&) -> FileProbeResult {
        return {ProbeStatus::ToHydrate, FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS, 31457280};
    };

    // 模拟 WriteFileTarget：未指定 filename 且 allowHydration=false 时先走 R4 门禁，
    // 命中云端占位符即刻拒绝，绝不调用 TryGetTrackInfoForPath / IsWholeFileSingleTrack。
    auto runFileTargetGate = [&](const std::string& filename, bool allowHydration) -> std::optional<api::Failure> {
        if (filename.empty()) {
            if (auto refusal = CheckWriteGate(audioInputs, allowHydration, "preflight", cloudProbe)) {
                return refusal;
            }
            // 仅在门禁通过后才可能读取音频文件推断文件名
            ++audioReadCalls;
        }
        return std::nullopt;
    };

    const auto refusal = runFileTargetGate(/*filename=*/"", /*allowHydration=*/false);
    ASSERT_TRUE(refusal.has_value());
    EXPECT_EQ(audioReadCalls, 0);
    EXPECT_EQ(refusal->code, std::string(ApiErrorCode::CLOUD_HYDRATION_REQUIRED));
    const json envelope = api::results::FailureToJson(*refusal);
    EXPECT_FALSE(envelope["success"].get<bool>());
    EXPECT_EQ(envelope["code"], "CLOUD_HYDRATION_REQUIRED");
    EXPECT_EQ(envelope["details"]["stage"], "preflight");
    EXPECT_EQ(envelope["details"]["toHydrateTotal"], 1);
    EXPECT_EQ(envelope["details"]["estimatedBytes"], 31457280);

    // 指定显式 filename 时，不检查音频、不读音频。
    EXPECT_FALSE(runFileTargetGate(/*filename=*/"song.lrc", /*allowHydration=*/false).has_value());
    EXPECT_EQ(audioReadCalls, 0);

    // 显式 allowHydration=true 时允许进入自动推断路径。
    EXPECT_FALSE(runFileTargetGate(/*filename=*/"", /*allowHydration=*/true).has_value());
    EXPECT_EQ(audioReadCalls, 1);
}

TEST(LyricsWriteGuard, SchemaSaveParamsAndResultSupportAllowHydrationAndRequestId) {
    lyrics::SaveParams params;
    std::string error;
    ASSERT_TRUE(FromJson(
        json{{"path", R"(D:\Music\a.flac)"}, {"lyrics", "[00:01.00]Hello"}},
        params, error)) << error;
    EXPECT_FALSE(params.allowHydration.has_value());
    EXPECT_FALSE(params.allowHydration.value_or(false));

    lyrics::SaveParams explicitParams;
    ASSERT_TRUE(FromJson(
        json{{"path", R"(D:\Music\a.flac)"},
             {"lyrics", "[00:01.00]Hello"},
             {"allowHydration", true}},
        explicitParams, error)) << error;
    ASSERT_TRUE(explicitParams.allowHydration.has_value());
    EXPECT_TRUE(*explicitParams.allowHydration);

    lyrics::SaveResult fileResult;
    fileResult.savedTo = R"(D:\Music\a.lrc)";
    fileResult.requestId = 77;
    const json serialized = ToJson(fileResult);
    EXPECT_EQ(serialized["savedTo"], R"(D:\Music\a.lrc)");
    EXPECT_EQ(serialized["requestId"], 77);
}

TEST(LyricsPathScope, TrustedMediaContextPathAllowedForBothTrueAndFalse) {
    int trustedChecks = 0;
    const auto inLibrary = [&](std::string& /*reasonOut*/) {
        ++trustedChecks;
        return true;
    };

    for (const char* method : {"lyrics.get", "lyrics.exists", "lyrics.save"}) {
        const bool isRead = std::string_view(method) != "lyrics.save";
        const auto allowTrue = lyrics_file_policy::CheckLyricsPathScope(
            method, /*allowOutsideMediaLibrary=*/true, inLibrary, isRead);
        EXPECT_TRUE(allowTrue.allowed) << method;
        EXPECT_TRUE(allowTrue.error.empty()) << method;

        const auto allowFalse = lyrics_file_policy::CheckLyricsPathScope(
            method, /*allowOutsideMediaLibrary=*/false, inLibrary, isRead);
        EXPECT_TRUE(allowFalse.allowed) << method;
        EXPECT_TRUE(allowFalse.error.empty()) << method;
    }
    // Only the three `allowOutsideMediaLibrary=false` checks consult the trusted-context predicate.
    EXPECT_EQ(trustedChecks, 3);
}

TEST(LyricsPathScope, OutsideMediaLibraryDeniedWithPermissionDeniedWhenFalse) {
    const std::string outsidePath = R"(C:\Users\alice\OneDrive\Music\secret.flac)";
    const auto notInTrustedContext = [](std::string& reasonOut) {
        // Mirrors PathSecurity::ValidateMediaWriteAccess error message for untrusted paths.
        reasonOut = "Write access denied: path is not in trusted media context";
        return false;
    };

    for (const char* method : {"lyrics.get", "lyrics.exists"}) {
        const auto decision = lyrics_file_policy::CheckLyricsPathScope(
            method, /*allowOutsideMediaLibrary=*/false, notInTrustedContext, /*isReadOperation=*/true);
        ASSERT_FALSE(decision.allowed) << method;
        const api::Failure failure = api::Fail(decision.error, ApiErrorCode::PERMISSION_DENIED);
        EXPECT_EQ(failure.code, std::string(ApiErrorCode::PERMISSION_DENIED));
        const json envelope = api::results::FailureToJson(failure);
        EXPECT_FALSE(envelope["success"].get<bool>());
        EXPECT_EQ(envelope["code"], "PERMISSION_DENIED");
        EXPECT_EQ(envelope["error"],
                  std::string(method) + ": path security denied for 'path': Access denied: path is not in trusted media context");
        EXPECT_EQ(envelope["error"].get<std::string>().find(outsidePath), std::string::npos);
    }

    const auto saveDecision = lyrics_file_policy::CheckLyricsPathScope(
        "lyrics.save", /*allowOutsideMediaLibrary=*/false, notInTrustedContext, /*isReadOperation=*/false);
    ASSERT_FALSE(saveDecision.allowed);
    const api::Failure saveFailure = api::Fail(saveDecision.error, ApiErrorCode::PERMISSION_DENIED);
    EXPECT_EQ(saveFailure.code, std::string(ApiErrorCode::PERMISSION_DENIED));
    EXPECT_EQ(saveFailure.error,
              "lyrics.save: path security denied for 'path': Write access denied: path is not in trusted media context");
}

TEST(LyricsPathScope, OutsideMediaLibraryAllowedWhenTrueOrHostDefault) {
    int trustedChecks = 0;
    const auto notInTrustedContext = [&](std::string& reasonOut) {
        ++trustedChecks;
        reasonOut = "Write access denied: path is not in trusted media context";
        return false;
    };

    for (const char* method : {"lyrics.get", "lyrics.exists", "lyrics.save"}) {
        const bool isRead = std::string_view(method) != "lyrics.save";
        const auto decision = lyrics_file_policy::CheckLyricsPathScope(
            method, /*allowOutsideMediaLibrary=*/true, notInTrustedContext, isRead);
        EXPECT_TRUE(decision.allowed) << method;
        EXPECT_TRUE(decision.error.empty()) << method;
    }
    EXPECT_EQ(trustedChecks, 0);
}

TEST(LyricsPathScope, SchemaParamsParseAllowOutsideMediaLibraryAndDefaultTrueOnHost) {
    std::string error;

    // 1. lyrics.get
    lyrics::GetParams getDefault;
    ASSERT_TRUE(FromJson(json{{"path", R"(D:\Music\a.flac)"}}, getDefault, error)) << error;
    EXPECT_FALSE(getDefault.allowOutsideMediaLibrary.has_value());
    EXPECT_TRUE(getDefault.allowOutsideMediaLibrary.value_or(true));

    lyrics::GetParams getFalse;
    ASSERT_TRUE(FromJson(
        json{{"path", R"(D:\Music\a.flac)"}, {"allowOutsideMediaLibrary", false}},
        getFalse, error)) << error;
    ASSERT_TRUE(getFalse.allowOutsideMediaLibrary.has_value());
    EXPECT_FALSE(*getFalse.allowOutsideMediaLibrary);

    lyrics::GetParams getTrue;
    ASSERT_TRUE(FromJson(
        json{{"path", R"(D:\Music\a.flac)"}, {"allowOutsideMediaLibrary", true}},
        getTrue, error)) << error;
    ASSERT_TRUE(getTrue.allowOutsideMediaLibrary.has_value());
    EXPECT_TRUE(*getTrue.allowOutsideMediaLibrary);

    // 2. lyrics.exists
    lyrics::ExistsParams existsDefault;
    ASSERT_TRUE(FromJson(json{{"path", R"(D:\Music\a.flac)"}}, existsDefault, error)) << error;
    EXPECT_FALSE(existsDefault.allowOutsideMediaLibrary.has_value());
    EXPECT_TRUE(existsDefault.allowOutsideMediaLibrary.value_or(true));

    lyrics::ExistsParams existsFalse;
    ASSERT_TRUE(FromJson(
        json{{"path", R"(D:\Music\a.flac)"}, {"allowOutsideMediaLibrary", false}},
        existsFalse, error)) << error;
    ASSERT_TRUE(existsFalse.allowOutsideMediaLibrary.has_value());
    EXPECT_FALSE(*existsFalse.allowOutsideMediaLibrary);

    // 3. lyrics.save
    lyrics::SaveParams saveDefault;
    ASSERT_TRUE(FromJson(
        json{{"path", R"(D:\Music\a.flac)"}, {"lyrics", "[00:01.00]Hello"}},
        saveDefault, error)) << error;
    EXPECT_FALSE(saveDefault.allowOutsideMediaLibrary.has_value());
    EXPECT_TRUE(saveDefault.allowOutsideMediaLibrary.value_or(true));

    lyrics::SaveParams saveFalse;
    ASSERT_TRUE(FromJson(
        json{{"path", R"(D:\Music\a.flac)"},
             {"lyrics", "[00:01.00]Hello"},
             {"allowOutsideMediaLibrary", false}},
        saveFalse, error)) << error;
    ASSERT_TRUE(saveFalse.allowOutsideMediaLibrary.has_value());
    EXPECT_FALSE(*saveFalse.allowOutsideMediaLibrary);
}
