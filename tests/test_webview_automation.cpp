// test_webview_automation.cpp - webview.getAutomationStatus / webview.setAutomationEnabled
// 门禁（调用方 / 来源）、原生二次确认语义、取消不写配置、成功写配置并留痕及参数校验单测。
#include "pch.h"
#include "compat/fb2k_types.h"  // console:: stub before ErrorEnvelope.h / WebviewSchema.h
#include "api/WebviewAutomationPolicy.h"

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using nlohmann::json;
namespace wv = api::webview;
namespace automation = webview_automation;

namespace {

struct FakeAutomationEnv {
    bool configEnabled = false;
    bool activeThisProcess = false;
    bool ownerInteractive = true;
    bool confirmAnswer = false;
    bool failPersist = false;
    std::string isoUtc = "2026-12-06T12:34:56Z";
    std::int64_t epochMs = 1796560496000;

    int writeCalls = 0;
    int interactivityChecks = 0;
    int confirmCalls = 0;
    std::vector<std::string> confirmTemplates;
    std::vector<std::string> consoleLines;
    std::vector<std::string> auditRecords;

    automation::AutomationDeps MakeDeps() {
        automation::AutomationDeps deps;
        deps.readConfigEnabled = [this]() { return configEnabled; };
        deps.readActiveThisProcess = [this]() { return activeThisProcess; };
        deps.writeConfigEnabled = [this](bool enabled) {
            ++writeCalls;
            if (!failPersist) {
                configEnabled = enabled;
            }
        };
        deps.isOwnerInteractive = [this]() {
            ++interactivityChecks;
            return ownerInteractive;
        };
        deps.confirmEnable = [this](const std::string& templateLabel) {
            ++confirmCalls;
            confirmTemplates.push_back(templateLabel);
            return confirmAnswer;
        };
        deps.logConsole = [this](const std::string& line) {
            consoleLines.push_back(line);
        };
        deps.saveAuditRecord = [this](const std::string& recordJson) {
            auditRecords.push_back(recordJson);
        };
        deps.nowIso8601Utc = [this]() { return isoUtc; };
        deps.nowEpochMs = [this]() { return epochMs; };
        return deps;
    }
};

automation::CallerAccessInfo MainDirCaller(std::string tpl = "foobox") {
    return {automation::CallerKind::StandaloneMain, automation::OriginKind::Directory, std::move(tpl)};
}

automation::CallerAccessInfo PanelDirCaller(std::string tpl = "foobox") {
    return {automation::CallerKind::HostPanel, automation::OriginKind::Directory, std::move(tpl)};
}

}  // namespace

// ============================================
// Gate 1: Caller kind (reject PopupWindow / MenuOverlay / Unknown)
// ============================================

TEST(WebviewAutomationGate, RejectsPopupMenuOverlayAndUnknownCallers) {
    const automation::CallerKind deniedCallers[] = {
        automation::CallerKind::PopupWindow,
        automation::CallerKind::MenuOverlay,
        automation::CallerKind::Unknown,
    };

    for (automation::CallerKind kind : deniedCallers) {
        FakeAutomationEnv env;
        env.confirmAnswer = true;
        const automation::CallerAccessInfo caller{kind, automation::OriginKind::Directory, "foobox"};

        const json statusResp = automation::HandleGetAutomationStatus(caller, env.MakeDeps()).ToJson();
        EXPECT_FALSE(statusResp["success"].get<bool>());
        EXPECT_EQ(statusResp["code"].get<std::string>(), ApiErrorCode::PERMISSION_DENIED);

        const json setResp = automation::HandleSetAutomationEnabled(caller, true, env.MakeDeps()).ToJson();
        EXPECT_FALSE(setResp["success"].get<bool>());
        EXPECT_EQ(setResp["code"].get<std::string>(), ApiErrorCode::PERMISSION_DENIED);

        EXPECT_EQ(env.confirmCalls, 0);
        EXPECT_EQ(env.writeCalls, 0);
        EXPECT_FALSE(env.configEnabled);
        EXPECT_TRUE(env.consoleLines.empty());
        EXPECT_TRUE(env.auditRecords.empty());
    }
}

// ============================================
// Gate 2: Origin kind (only Directory allowed)
// ============================================

TEST(WebviewAutomationGate, RejectsNonDirectoryOriginsForMainAndHostPanel) {
    const automation::CallerKind allowedCallers[] = {
        automation::CallerKind::StandaloneMain,
        automation::CallerKind::HostPanel,
    };
    const automation::OriginKind deniedOrigins[] = {
        automation::OriginKind::Url,
        automation::OriginKind::DevServer,
        automation::OriginKind::BuiltInPage,
        automation::OriginKind::None,
    };

    for (automation::CallerKind callerKind : allowedCallers) {
        for (automation::OriginKind originKind : deniedOrigins) {
            FakeAutomationEnv env;
            env.confirmAnswer = true;
            const automation::CallerAccessInfo caller{callerKind, originKind, "foobox"};

            const json statusResp = automation::HandleGetAutomationStatus(caller, env.MakeDeps()).ToJson();
            EXPECT_FALSE(statusResp["success"].get<bool>());
            EXPECT_EQ(statusResp["code"].get<std::string>(), ApiErrorCode::PERMISSION_DENIED);

            const json setResp = automation::HandleSetAutomationEnabled(caller, true, env.MakeDeps()).ToJson();
            EXPECT_FALSE(setResp["success"].get<bool>());
            EXPECT_EQ(setResp["code"].get<std::string>(), ApiErrorCode::PERMISSION_DENIED);

            EXPECT_EQ(env.confirmCalls, 0);
            EXPECT_EQ(env.writeCalls, 0);
            EXPECT_FALSE(env.configEnabled);
            EXPECT_TRUE(env.consoleLines.empty());
            EXPECT_TRUE(env.auditRecords.empty());
        }
    }
}

// ============================================
// Read-only status
// ============================================

TEST(WebviewAutomationStatus, ReportsConfigAndProcessSnapshotForAllowedCallers) {
    FakeAutomationEnv env;
    env.configEnabled = true;
    env.activeThisProcess = false;

    const json mainResp = automation::HandleGetAutomationStatus(MainDirCaller(), env.MakeDeps()).ToJson();
    EXPECT_TRUE(mainResp["success"].get<bool>());
    EXPECT_TRUE(mainResp["supported"].get<bool>());
    EXPECT_TRUE(mainResp["configEnabled"].get<bool>());
    EXPECT_FALSE(mainResp["activeThisProcess"].get<bool>());

    env.configEnabled = false;
    env.activeThisProcess = true;
    const json panelResp = automation::HandleGetAutomationStatus(PanelDirCaller(), env.MakeDeps()).ToJson();
    EXPECT_TRUE(panelResp["success"].get<bool>());
    EXPECT_TRUE(panelResp["supported"].get<bool>());
    EXPECT_FALSE(panelResp["configEnabled"].get<bool>());
    EXPECT_TRUE(panelResp["activeThisProcess"].get<bool>());

    EXPECT_EQ(env.confirmCalls, 0);
    EXPECT_EQ(env.writeCalls, 0);
    EXPECT_TRUE(env.consoleLines.empty());
    EXPECT_TRUE(env.auditRecords.empty());
}

// ============================================
// Gate 3: Confirmation cancel does not write config or audit
// ============================================

TEST(WebviewAutomationSet, EnableCanceledLeavesConfigAndAuditUntouched) {
    FakeAutomationEnv env;
    env.configEnabled = false;
    env.activeThisProcess = false;
    env.confirmAnswer = false;

    const json resp = automation::HandleSetAutomationEnabled(
                          MainDirCaller("fang-foobox"), true, env.MakeDeps())
                          .ToJson();
    EXPECT_FALSE(resp["success"].get<bool>());
    EXPECT_EQ(resp["code"].get<std::string>(), ApiErrorCode::USER_CANCELED);

    EXPECT_EQ(env.confirmCalls, 1);
    ASSERT_EQ(env.confirmTemplates.size(), 1u);
    EXPECT_EQ(env.confirmTemplates[0], "fang-foobox");
    EXPECT_EQ(env.writeCalls, 0);
    EXPECT_FALSE(env.configEnabled);
    EXPECT_TRUE(env.consoleLines.empty());
    EXPECT_TRUE(env.auditRecords.empty());
}

// ============================================
// Gate 3 + Gate 5: Enable confirmed writes config, logs console, persists audit
// ============================================

TEST(WebviewAutomationSet, EnableConfirmedWritesConfigAndRecordsAudit) {
    FakeAutomationEnv env;
    env.configEnabled = false;
    env.activeThisProcess = false;
    env.confirmAnswer = true;

    const json resp = automation::HandleSetAutomationEnabled(
                          PanelDirCaller("fang-foobox"), true, env.MakeDeps())
                          .ToJson();
    EXPECT_TRUE(resp["success"].get<bool>());
    EXPECT_TRUE(resp["supported"].get<bool>());
    EXPECT_TRUE(resp["changed"].get<bool>());
    EXPECT_TRUE(resp["configEnabled"].get<bool>());
    EXPECT_FALSE(resp["activeThisProcess"].get<bool>());

    EXPECT_EQ(env.confirmCalls, 1);
    EXPECT_EQ(env.writeCalls, 1);
    EXPECT_TRUE(env.configEnabled);

    ASSERT_EQ(env.consoleLines.size(), 1u);
    EXPECT_EQ(
        env.consoleLines[0],
        "[WebView2 UI][Security] CDP remote debugging changed: false -> true "
        "(source=webview.setAutomationEnabled, template=fang-foobox)");

    ASSERT_EQ(env.auditRecords.size(), 1u);
    const json audit = json::parse(env.auditRecords[0]);
    EXPECT_EQ(audit["timestamp"].get<std::string>(), env.isoUtc);
    EXPECT_EQ(audit["timestampMs"].get<std::int64_t>(), env.epochMs);
    EXPECT_EQ(audit["source"].get<std::string>(), "webview.setAutomationEnabled");
    EXPECT_EQ(audit["template"].get<std::string>(), "fang-foobox");
    EXPECT_FALSE(audit["oldEnabled"].get<bool>());
    EXPECT_TRUE(audit["newEnabled"].get<bool>());
}

// ============================================
// Disable (true -> false) skips confirmation and writes config + audit
// ============================================

TEST(WebviewAutomationSet, DisableSkipsConfirmationAndRecordsAudit) {
    FakeAutomationEnv env;
    env.configEnabled = true;
    env.activeThisProcess = true;
    env.confirmAnswer = false;  // must not matter on disable

    const json resp = automation::HandleSetAutomationEnabled(
                          MainDirCaller("default"), false, env.MakeDeps())
                          .ToJson();
    EXPECT_TRUE(resp["success"].get<bool>());
    EXPECT_TRUE(resp["supported"].get<bool>());
    EXPECT_TRUE(resp["changed"].get<bool>());
    EXPECT_FALSE(resp["configEnabled"].get<bool>());
    EXPECT_TRUE(resp["activeThisProcess"].get<bool>());

    EXPECT_EQ(env.confirmCalls, 0);
    EXPECT_EQ(env.writeCalls, 1);
    EXPECT_FALSE(env.configEnabled);

    ASSERT_EQ(env.consoleLines.size(), 1u);
    EXPECT_EQ(
        env.consoleLines[0],
        "[WebView2 UI][Security] CDP remote debugging changed: true -> false "
        "(source=webview.setAutomationEnabled, template=default)");

    ASSERT_EQ(env.auditRecords.size(), 1u);
    const json audit = json::parse(env.auditRecords[0]);
    EXPECT_EQ(audit["source"].get<std::string>(), "webview.setAutomationEnabled");
    EXPECT_EQ(audit["template"].get<std::string>(), "default");
    EXPECT_TRUE(audit["oldEnabled"].get<bool>());
    EXPECT_FALSE(audit["newEnabled"].get<bool>());
}

// ============================================
// No-op transitions & edge cases
// ============================================

TEST(WebviewAutomationSet, NoOpTransitionSkipsPromptWriteAndAudit) {
    {
        FakeAutomationEnv env;
        env.configEnabled = true;
        env.activeThisProcess = true;
        const json resp = automation::HandleSetAutomationEnabled(
                              MainDirCaller("foobox"), true, env.MakeDeps())
                              .ToJson();
        EXPECT_TRUE(resp["success"].get<bool>());
        EXPECT_TRUE(resp["supported"].get<bool>());
        EXPECT_FALSE(resp["changed"].get<bool>());
        EXPECT_TRUE(resp["configEnabled"].get<bool>());
        EXPECT_TRUE(resp["activeThisProcess"].get<bool>());
        EXPECT_EQ(env.confirmCalls, 0);
        EXPECT_EQ(env.writeCalls, 0);
        EXPECT_TRUE(env.consoleLines.empty());
        EXPECT_TRUE(env.auditRecords.empty());
    }
    {
        FakeAutomationEnv env;
        env.configEnabled = false;
        env.activeThisProcess = false;
        const json resp = automation::HandleSetAutomationEnabled(
                              PanelDirCaller("foobox"), false, env.MakeDeps())
                              .ToJson();
        EXPECT_TRUE(resp["success"].get<bool>());
        EXPECT_TRUE(resp["supported"].get<bool>());
        EXPECT_FALSE(resp["changed"].get<bool>());
        EXPECT_FALSE(resp["configEnabled"].get<bool>());
        EXPECT_FALSE(resp["activeThisProcess"].get<bool>());
        EXPECT_EQ(env.confirmCalls, 0);
        EXPECT_EQ(env.writeCalls, 0);
        EXPECT_TRUE(env.consoleLines.empty());
        EXPECT_TRUE(env.auditRecords.empty());
    }
}

TEST(WebviewAutomationSet, EmptyTemplateLabelFallsBackToUnknownAndPersistFailureReturnsError) {
    FakeAutomationEnv env;
    env.configEnabled = false;
    env.confirmAnswer = true;
    env.failPersist = true;

    const json resp = automation::HandleSetAutomationEnabled(
                          MainDirCaller(""), true, env.MakeDeps())
                          .ToJson();
    EXPECT_FALSE(resp["success"].get<bool>());
    EXPECT_EQ(resp["code"].get<std::string>(), ApiErrorCode::OPERATION_FAILED);
    ASSERT_EQ(env.confirmTemplates.size(), 1u);
    EXPECT_EQ(env.confirmTemplates[0], "<unknown>");
    EXPECT_TRUE(env.consoleLines.empty());
    EXPECT_TRUE(env.auditRecords.empty());
}

// ============================================
// Interactive owner gate (reject hidden/minimized/invalid owner on false -> true)
// ============================================

TEST(WebviewAutomationOwnerInteractivity, EvaluatesValidVisibleNonMinimizedStates) {
    EXPECT_FALSE(automation::IsOwnerWindowInteractive({false, false, false}));
    EXPECT_FALSE(automation::IsOwnerWindowInteractive({false, true, false}));
    EXPECT_FALSE(automation::IsOwnerWindowInteractive({true, false, false}));
    EXPECT_FALSE(automation::IsOwnerWindowInteractive({true, true, true}));
    EXPECT_FALSE(automation::IsOwnerWindowInteractive({true, false, true}));
    EXPECT_TRUE(automation::IsOwnerWindowInteractive({true, true, false}));
}

TEST(WebviewAutomationSet, RejectsEnableWhenOwnerNotInteractiveWithoutConfirmWriteOrAudit) {
    const automation::CallerAccessInfo callers[] = {
        MainDirCaller("fang-foobox"),
        PanelDirCaller("fang-foobox"),
    };

    for (const auto& caller : callers) {
        FakeAutomationEnv env;
        env.configEnabled = false;
        env.activeThisProcess = false;
        env.ownerInteractive = false;
        env.confirmAnswer = true;  // must never be reached

        const json resp = automation::HandleSetAutomationEnabled(
                              caller, true, env.MakeDeps())
                              .ToJson();
        EXPECT_FALSE(resp["success"].get<bool>());
        EXPECT_EQ(resp["code"].get<std::string>(), ApiErrorCode::PERMISSION_DENIED);
        EXPECT_NE(resp["error"].get<std::string>().find("visible"), std::string::npos);

        EXPECT_EQ(env.interactivityChecks, 1);
        EXPECT_EQ(env.confirmCalls, 0);
        EXPECT_EQ(env.writeCalls, 0);
        EXPECT_FALSE(env.configEnabled);
        EXPECT_TRUE(env.consoleLines.empty());
        EXPECT_TRUE(env.auditRecords.empty());
    }

    // Fail-closed: unset isOwnerInteractive callback also blocks enable before prompt.
    {
        FakeAutomationEnv env;
        env.configEnabled = false;
        env.confirmAnswer = true;
        auto deps = env.MakeDeps();
        deps.isOwnerInteractive = nullptr;

        const json resp = automation::HandleSetAutomationEnabled(
                              MainDirCaller("fang-foobox"), true, deps)
                              .ToJson();
        EXPECT_FALSE(resp["success"].get<bool>());
        EXPECT_EQ(resp["code"].get<std::string>(), ApiErrorCode::PERMISSION_DENIED);
        EXPECT_EQ(env.confirmCalls, 0);
        EXPECT_EQ(env.writeCalls, 0);
        EXPECT_FALSE(env.configEnabled);
        EXPECT_TRUE(env.consoleLines.empty());
        EXPECT_TRUE(env.auditRecords.empty());
    }
}

TEST(WebviewAutomationSet, VisibleOwnerProceedsThroughConfirmationStub) {
    {
        FakeAutomationEnv env;
        env.configEnabled = false;
        env.ownerInteractive = true;
        env.confirmAnswer = true;

        const json resp = automation::HandleSetAutomationEnabled(
                              MainDirCaller("fang-foobox"), true, env.MakeDeps())
                              .ToJson();
        EXPECT_TRUE(resp["success"].get<bool>());
        EXPECT_TRUE(resp["changed"].get<bool>());
        EXPECT_TRUE(resp["configEnabled"].get<bool>());
        EXPECT_EQ(env.interactivityChecks, 1);
        EXPECT_EQ(env.confirmCalls, 1);
        EXPECT_EQ(env.writeCalls, 1);
        EXPECT_EQ(env.consoleLines.size(), 1u);
        EXPECT_EQ(env.auditRecords.size(), 1u);
    }
    {
        FakeAutomationEnv env;
        env.configEnabled = false;
        env.ownerInteractive = true;
        env.confirmAnswer = false;

        const json resp = automation::HandleSetAutomationEnabled(
                              MainDirCaller("fang-foobox"), true, env.MakeDeps())
                              .ToJson();
        EXPECT_FALSE(resp["success"].get<bool>());
        EXPECT_EQ(resp["code"].get<std::string>(), ApiErrorCode::USER_CANCELED);
        EXPECT_EQ(env.interactivityChecks, 1);
        EXPECT_EQ(env.confirmCalls, 1);
        EXPECT_EQ(env.writeCalls, 0);
        EXPECT_FALSE(env.configEnabled);
        EXPECT_TRUE(env.consoleLines.empty());
        EXPECT_TRUE(env.auditRecords.empty());
    }
}

TEST(WebviewAutomationSet, DisableBypassesOwnerInteractivityAndConfirmation) {
    FakeAutomationEnv env;
    env.configEnabled = true;
    env.activeThisProcess = true;
    env.ownerInteractive = false;
    env.confirmAnswer = false;

    const json statusResp = automation::HandleGetAutomationStatus(
                                MainDirCaller("foobox"), env.MakeDeps())
                                .ToJson();
    EXPECT_TRUE(statusResp["success"].get<bool>());
    EXPECT_TRUE(statusResp["configEnabled"].get<bool>());

    const json resp = automation::HandleSetAutomationEnabled(
                          MainDirCaller("foobox"), false, env.MakeDeps())
                          .ToJson();
    EXPECT_TRUE(resp["success"].get<bool>());
    EXPECT_TRUE(resp["supported"].get<bool>());
    EXPECT_TRUE(resp["changed"].get<bool>());
    EXPECT_FALSE(resp["configEnabled"].get<bool>());
    EXPECT_TRUE(resp["activeThisProcess"].get<bool>());

    EXPECT_EQ(env.interactivityChecks, 0);
    EXPECT_EQ(env.confirmCalls, 0);
    EXPECT_EQ(env.writeCalls, 1);
    EXPECT_FALSE(env.configEnabled);
    EXPECT_EQ(env.consoleLines.size(), 1u);
    ASSERT_EQ(env.auditRecords.size(), 1u);
    const json audit = json::parse(env.auditRecords[0]);
    EXPECT_TRUE(audit["oldEnabled"].get<bool>());
    EXPECT_FALSE(audit["newEnabled"].get<bool>());
}

// ============================================
// Schema contract: strictly no port / origins / devtools / restart params
// ============================================

TEST(WebviewAutomationSchema, SetAutomationEnabledParamsOnlyAcceptsBooleanEnabled) {
    wv::SetAutomationEnabledParams params;
    std::string error;

    EXPECT_TRUE(wv::FromJson(json{{"enabled", true}}, params, error));
    EXPECT_TRUE(params.enabled);

    EXPECT_TRUE(wv::FromJson(json{{"enabled", false}}, params, error));
    EXPECT_FALSE(params.enabled);

    EXPECT_FALSE(wv::FromJson(json::object(), params, error));
    EXPECT_FALSE(wv::FromJson(json{{"enabled", "true"}}, params, error));
    EXPECT_FALSE(wv::FromJson(json{{"enabled", true}, {"port", 9222}}, params, error));
    EXPECT_FALSE(wv::FromJson(json{{"enabled", true}, {"restart", true}}, params, error));
}

// ============================================
// CDP loopback binding & forbidden --remote-allow-origins guard
// ============================================

TEST(WebviewEnvironmentCdpFlags, BindsLoopbackOnlyAndForbidsRemoteAllowOrigins) {
    const auto envPath = std::filesystem::path(__FILE__).parent_path().parent_path()
        / "src" / "webview" / "WebViewEnvironment.cpp";
    std::ifstream in(envPath);
    ASSERT_TRUE(in.is_open()) << "Could not open " << envPath.string();
    std::ostringstream buffer;
    buffer << in.rdbuf();
    const std::string content = buffer.str();

    EXPECT_NE(content.find("--remote-debugging-port="), std::string::npos);
    EXPECT_NE(content.find("--remote-debugging-address=127.0.0.1"), std::string::npos);
    EXPECT_EQ(content.find("--remote-allow-origins"), std::string::npos);
}
