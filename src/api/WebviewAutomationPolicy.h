#pragma once

// WebviewAutomationPolicy.h - SDK-free policy, confirmation, and audit core
// for webview.getAutomationStatus and webview.setAutomationEnabled.
//
// Kept free of foobar2000 SDK and Win32 UI calls so unit tests can exercise
// the exact production gates, confirmation transitions, and audit formatting.

#include "api/ApiResult.h"
#include "api/ErrorEnvelope.h"
#include "api/generated/WebviewSchema.h"

#include <cstdint>
#include <functional>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>

namespace webview_automation {

// Independent fb2k::configStore key recording the latest automation toggle audit entry
// (no cfg_var GUID added or modified).
inline constexpr const char* kAuditConfigStoreKey = "foo_ui_webview2.security.cdp_automation_audit";
inline constexpr const char* kAuditSource = "webview.setAutomationEnabled";

enum class CallerKind {
    StandaloneMain,  // Standalone MainWindow (WebViewUI or BackgroundService)
    HostPanel,       // Host-managed DUI/CUI WebViewPanel (IsPanelMode() == true)
    PopupWindow,     // WindowManager PopupWindow (rejected)
    MenuOverlay,     // MenuOverlayHost root/submenu overlay (rejected)
    Unknown,         // Invalid or unrecognized caller HWND (rejected)
};

enum class OriginKind {
    None,
    DevServer,
    Url,
    Directory,
    BuiltInPage,
};

struct CallerAccessInfo {
    CallerKind callerKind = CallerKind::Unknown;
    OriginKind originKind = OriginKind::None;
    std::string templateName;
};

struct GateResult {
    bool allowed = false;
    const char* errorCode = nullptr;
    std::string errorMessage;
};

// Gate 1 (Caller) + Gate 2 (Origin).
// Allowed ONLY when:
//   - callerKind is StandaloneMain or HostPanel (PopupWindow / MenuOverlay / Unknown rejected)
//   - originKind is Directory (Url / DevServer / BuiltInPage / None rejected)
inline GateResult EvaluateAccess(const CallerAccessInfo& info) {
    switch (info.callerKind) {
    case CallerKind::StandaloneMain:
    case CallerKind::HostPanel:
        break;
    case CallerKind::PopupWindow:
        return {false, ApiErrorCode::PERMISSION_DENIED,
                "Automation API is not available from popup windows"};
    case CallerKind::MenuOverlay:
        return {false, ApiErrorCode::PERMISSION_DENIED,
                "Automation API is not available from menu overlay windows"};
    case CallerKind::Unknown:
    default:
        return {false, ApiErrorCode::PERMISSION_DENIED,
                "Automation API requires the main window or a host-managed panel"};
    }

    if (info.originKind != OriginKind::Directory) {
        return {false, ApiErrorCode::PERMISSION_DENIED,
                "Automation API requires a locally loaded template"};
    }

    return {true, nullptr, {}};
}

inline std::string ResolveTemplateLabel(const CallerAccessInfo& info) {
    return info.templateName.empty() ? std::string("<unknown>") : info.templateName;
}

inline std::string FormatAuditConsoleLine(bool oldEnabled, bool newEnabled,
                                          std::string_view templateLabel) {
    std::string line = "[WebView2 UI][Security] CDP remote debugging changed: ";
    line += oldEnabled ? "true" : "false";
    line += " -> ";
    line += newEnabled ? "true" : "false";
    line += " (source=";
    line += kAuditSource;
    line += ", template=";
    line.append(templateLabel.data(), templateLabel.size());
    line += ")";
    return line;
}

inline nlohmann::json BuildAuditRecord(bool oldEnabled, bool newEnabled,
                                       std::string_view templateLabel,
                                       std::string_view timestampIsoUtc,
                                       std::int64_t timestampMs) {
    return nlohmann::json{
        {"timestamp", std::string(timestampIsoUtc)},
        {"timestampMs", timestampMs},
        {"source", kAuditSource},
        {"template", std::string(templateLabel)},
        {"oldEnabled", oldEnabled},
        {"newEnabled", newEnabled},
    };
}

struct OwnerWindowState {
    bool valid = false;
    bool visible = false;
    bool minimized = false;
};

// Interactive owner gate for modal confirmation dialogs:
// the owner HWND must exist, be visible, and not be minimized.
inline bool IsOwnerWindowInteractive(const OwnerWindowState& state) {
    return state.valid && state.visible && !state.minimized;
}

struct AutomationDeps {
    std::function<bool()> readConfigEnabled;
    std::function<bool()> readActiveThisProcess;
    std::function<void(bool)> writeConfigEnabled;
    std::function<bool()> isOwnerInteractive;
    std::function<bool(const std::string& templateLabel)> confirmEnable;
    std::function<void(const std::string& consoleLine)> logConsole;
    std::function<void(const std::string& auditJson)> saveAuditRecord;
    std::function<std::string()> nowIso8601Utc;
    std::function<std::int64_t()> nowEpochMs;
};

inline api::Result<api::webview::GetAutomationStatusResult> HandleGetAutomationStatus(
    const CallerAccessInfo& callerInfo, const AutomationDeps& deps) {
    const GateResult gate = EvaluateAccess(callerInfo);
    if (!gate.allowed) {
        return api::Fail(gate.errorMessage, gate.errorCode);
    }

    api::webview::GetAutomationStatusResult result;
    result.supported = true;
    result.configEnabled = deps.readConfigEnabled ? deps.readConfigEnabled() : false;
    result.activeThisProcess = deps.readActiveThisProcess ? deps.readActiveThisProcess() : false;
    return result;
}

inline api::Result<api::webview::SetAutomationEnabledResult> HandleSetAutomationEnabled(
    const CallerAccessInfo& callerInfo, bool desiredEnabled, const AutomationDeps& deps) {
    const GateResult gate = EvaluateAccess(callerInfo);
    if (!gate.allowed) {
        return api::Fail(gate.errorMessage, gate.errorCode);
    }

    const bool oldEnabled = deps.readConfigEnabled ? deps.readConfigEnabled() : false;
    const bool activeBefore = deps.readActiveThisProcess ? deps.readActiveThisProcess() : false;

    // No-op: already at the requested state. Never prompt or write config/audit.
    if (desiredEnabled == oldEnabled) {
        api::webview::SetAutomationEnabledResult result;
        result.supported = true;
        result.changed = false;
        result.configEnabled = oldEnabled;
        result.activeThisProcess = activeBefore;
        return result;
    }

    const std::string templateLabel = ResolveTemplateLabel(callerInfo);

    // Gate 3: false -> true MUST run inside a visible, non-minimized owner window and
    // obtain explicit native confirmation; true -> false proceeds directly without confirmation.
    if (!oldEnabled && desiredEnabled) {
        const bool interactive = deps.isOwnerInteractive && deps.isOwnerInteractive();
        if (!interactive) {
            return api::Fail(
                "Enabling automation must be performed inside a visible, non-minimized foobar2000 main window",
                ApiErrorCode::PERMISSION_DENIED);
        }
        const bool confirmed = deps.confirmEnable && deps.confirmEnable(templateLabel);
        if (!confirmed) {
            return api::Fail("User canceled enabling automation", ApiErrorCode::USER_CANCELED);
        }
    }

    if (deps.writeConfigEnabled) {
        deps.writeConfigEnabled(desiredEnabled);
    }

    const bool newEnabled = deps.readConfigEnabled ? deps.readConfigEnabled() : desiredEnabled;
    const bool activeAfter = deps.readActiveThisProcess ? deps.readActiveThisProcess() : activeBefore;
    if (newEnabled != desiredEnabled) {
        return api::Fail("Failed to persist automation configuration", ApiErrorCode::OPERATION_FAILED);
    }

    const bool changed = (newEnabled != oldEnabled);
    if (changed) {
        if (deps.logConsole) {
            deps.logConsole(FormatAuditConsoleLine(oldEnabled, newEnabled, templateLabel));
        }
        if (deps.saveAuditRecord) {
            const std::string isoUtc = deps.nowIso8601Utc ? deps.nowIso8601Utc() : std::string{};
            const std::int64_t epochMs = deps.nowEpochMs ? deps.nowEpochMs() : 0;
            deps.saveAuditRecord(
                BuildAuditRecord(oldEnabled, newEnabled, templateLabel, isoUtc, epochMs).dump());
        }
    }

    api::webview::SetAutomationEnabledResult result;
    result.supported = true;
    result.changed = changed;
    result.configEnabled = newEnabled;
    result.activeThisProcess = activeAfter;
    return result;
}

}  // namespace webview_automation
