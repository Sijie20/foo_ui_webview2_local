// WebviewApi.cpp - webview.* API
//
// Shapes are declared in src/api/schema/webview.ts; the parameter and result
// structs come from the generated WebviewSchema.h.

#include "pch.h"
#include "api/WebviewApi.h"
#include "api/CallerContext.h"
#include "api/ErrorEnvelope.h"
#include "api/TypedApi.h"
#include "api/WebviewAutomationPolicy.h"
#include "api/generated/WebviewSchema.h"
#include "core/WebViewContext.h"
#include "core/WebViewPanel.h"
#include "prefs/PreferencesPage.h"
#include "settings/SecurityConfig.h"
#include "ui/BackgroundService.h"
#include "ui/UserInterface.h"
#include "utils/I18n.h"
#include "window/MainWindow.h"
#include "window/MenuOverlayHost.h"
#include "window/PopupWindow.h"
#include "window/WindowManager.h"

#include <chrono>
#include <commctrl.h>
#include <cstdio>
#include <ctime>
#include <iterator>

namespace {

namespace wv = api::webview;
namespace automation = webview_automation;
using Origin = WebViewPanel::FrontendOrigin;
using frontend_directory_policy::Source;

std::string ToUtf8(const std::wstring& text) {
    return pfc::stringcvt::string_utf8_from_wide(text.c_str()).get_ptr();
}

std::wstring ToWide(const std::string& text) {
    return pfc::stringcvt::string_wide_from_utf8(text.c_str()).get_ptr();
}

struct ScopedBoolFlag {
    bool& flag;
    explicit ScopedBoolFlag(bool& f) : flag(f) { flag = true; }
    ~ScopedBoolFlag() { flag = false; }
    ScopedBoolFlag(const ScopedBoolFlag&) = delete;
    ScopedBoolFlag& operator=(const ScopedBoolFlag&) = delete;
};

std::string CurrentUtcIso8601() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm utc{};
    if (gmtime_s(&utc, &tt) != 0) return {};
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ",
                  utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday,
                  utc.tm_hour, utc.tm_min, utc.tm_sec);
    return buf;
}

std::int64_t CurrentEpochMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

// 调用方自己的实例。DUI/CUI 面板以自己的 HWND 带面板指针登记在 WebViewContext；
// 主窗口、后台窗口与弹出窗口登记时不带面板指针，按顶级窗口逐个比对。
WebViewPanel* FindCallerInstance(const CallerContext& caller) {
    if (!caller.callerHwnd || !IsWindow(caller.callerHwnd)) return nullptr;
    if (WebViewPanel* panel = WebViewContext::GetInstance().GetPanelByHwnd(caller.callerHwnd)) return panel;

    const HWND topLevel = ::GetAncestor(caller.callerHwnd, GA_ROOT);
    if (auto* ui = WebViewUI::GetInstance()) {
        if (MainWindow* main = ui->GetMainWindow(); main && main->GetHwnd() == topLevel) return main;
    }
    if (MainWindow* background = background_service::GetBackgroundWindow();
        background && background->GetHwnd() == topLevel) {
        return background;
    }
    auto& manager = WindowManager::GetInstance();
    for (const std::string& id : manager.GetAllWindowIds()) {
        if (PopupWindow* popup = manager.GetPopup(id); popup && popup->GetHwnd() == topLevel) return popup;
    }
    return nullptr;
}

const char* DirectorySourceName(Source source) {
    switch (source) {
    case Source::PanelTemplate: return "panelTemplate";
    case Source::ActiveTemplate: return "activeTemplate";
    case Source::Bundled: return "componentDirectory";
    case Source::DefaultTemplate: return "defaultTemplate";
    default: return nullptr;
    }
}

api::Result<wv::GetSourceResult> WebviewGetSource(const wv::GetSourceParams&, const CallerContext& caller) {
    const WebViewPanel* instance = FindCallerInstance(caller);
    if (!instance) return api::Fail("Caller WebView not found", ApiErrorCode::NOT_FOUND);

    const Origin& origin = instance->GetFrontendOrigin();
    wv::GetSourceResult result;
    switch (origin.kind) {
    case Origin::Kind::DevServer:
        result.source = "devServer";
        result.url = ToUtf8(origin.url);
        break;
    case Origin::Kind::Url:
        result.source = "url";
        result.url = ToUtf8(origin.url);
        break;
    case Origin::Kind::Directory: {
        const char* name = DirectorySourceName(origin.directorySource);
        if (!name) return api::Fail("No page has been loaded into this WebView", ApiErrorCode::NOT_FOUND);
        result.source = name;
        result.directory = ToUtf8(origin.directory);
        if (!origin.templateName.empty()) result.templateName = origin.templateName;
        break;
    }
    case Origin::Kind::BuiltInPage:
        result.source = "builtInPage";
        break;
    default:
        return api::Fail("No page has been loaded into this WebView", ApiErrorCode::NOT_FOUND);
    }

    result.activeTemplateName = ToUtf8(webview_prefs::GetActiveTemplateName());
    try {
        result.templatesDirectory = ToUtf8(webview_prefs::GetWebResourcesBaseDir());
    } catch (const std::exception&) {
        // 建 webview-ui 目录失败时 filesystem 会抛异常；来源本身已经确定，照常报告
        result.templatesDirectory.clear();
    }
    return result;
}

// 安全门禁（1 调用方 + 2 来源）的宿主侧事实采集。
// 仅独立主窗口（WebViewUI MainWindow / BackgroundService MainWindow）或宿主受管 DUI/CUI 面板允许；
// PopupWindow、MenuOverlayHost 及未知 HWND 一律按非允许调用方分类，由策略层拒绝。
automation::CallerAccessInfo ResolveAutomationCaller(const CallerContext& caller, HWND& outOwnerHwnd) {
    automation::CallerAccessInfo info;
    outOwnerHwnd = nullptr;

    if (!caller.callerHwnd || !IsWindow(caller.callerHwnd)) {
        info.callerKind = automation::CallerKind::Unknown;
        return info;
    }

    // 显式拒绝 MenuOverlayHost（根菜单面与子菜单面）
    if (MenuOverlayHost::GetInstance().IsMenuSurfaceWindow(caller.callerHwnd)) {
        info.callerKind = automation::CallerKind::MenuOverlay;
        return info;
    }

    const HWND topLevel = ::GetAncestor(caller.callerHwnd, GA_ROOT);

    // 显式拒绝 WindowManager 管理的任意 PopupWindow
    auto& manager = WindowManager::GetInstance();
    for (const std::string& id : manager.GetAllWindowIds()) {
        if (PopupWindow* popup = manager.GetPopup(id); popup && popup->GetHwnd() == topLevel) {
            info.callerKind = automation::CallerKind::PopupWindow;
            return info;
        }
    }

    const WebViewPanel* instance = nullptr;
    if (WebViewPanel* panel = WebViewContext::GetInstance().GetPanelByHwnd(caller.callerHwnd);
        panel && panel->IsPanelMode()) {
        info.callerKind = automation::CallerKind::HostPanel;
        instance = panel;
        outOwnerHwnd = (topLevel && IsWindow(topLevel)) ? topLevel : caller.callerHwnd;
    } else if (auto* ui = WebViewUI::GetInstance();
               ui && ui->GetMainWindow() && ui->GetMainWindow()->GetHwnd() == topLevel) {
        info.callerKind = automation::CallerKind::StandaloneMain;
        instance = ui->GetMainWindow();
        outOwnerHwnd = topLevel;
    } else if (MainWindow* background = background_service::GetBackgroundWindow();
               background && background->GetHwnd() == topLevel) {
        info.callerKind = automation::CallerKind::StandaloneMain;
        instance = background;
        outOwnerHwnd = topLevel;
    } else {
        info.callerKind = automation::CallerKind::Unknown;
        return info;
    }

    const Origin& origin = instance->GetFrontendOrigin();
    switch (origin.kind) {
    case Origin::Kind::DevServer:
        info.originKind = automation::OriginKind::DevServer;
        break;
    case Origin::Kind::Url:
        info.originKind = automation::OriginKind::Url;
        break;
    case Origin::Kind::Directory: {
        const char* dirSource = DirectorySourceName(origin.directorySource);
        if (!dirSource) {
            info.originKind = automation::OriginKind::None;
            break;
        }
        info.originKind = automation::OriginKind::Directory;
        info.templateName = !origin.templateName.empty() ? origin.templateName : std::string(dirSource);
        break;
    }
    case Origin::Kind::BuiltInPage:
        info.originKind = automation::OriginKind::BuiltInPage;
        break;
    default:
        info.originKind = automation::OriginKind::None;
        break;
    }

    return info;
}

// 判定 owner 窗口当前是否可承载原生模态确认框（有效、可见、非最小化）。
// BackgroundService 等无可见窗口或最小化场景下拒绝弹框，避免模态框卡住主线程。
bool IsInteractiveOwnerWindow(HWND ownerHwnd) {
    if (!ownerHwnd || !IsWindow(ownerHwnd)) {
        return false;
    }
    const automation::OwnerWindowState ownerState{
        true,
        IsWindowVisible(ownerHwnd) != FALSE,
        IsIconic(ownerHwnd) != FALSE,
    };
    if (!automation::IsOwnerWindowInteractive(ownerState)) {
        return false;
    }
    const HWND root = ::GetAncestor(ownerHwnd, GA_ROOT);
    if (root && root != ownerHwnd) {
        const automation::OwnerWindowState rootState{
            IsWindow(root) != FALSE,
            IsWindowVisible(root) != FALSE,
            IsIconic(root) != FALSE,
        };
        if (!automation::IsOwnerWindowInteractive(rootState)) {
            return false;
        }
    }
    return true;
}

// 原生 Win32 二次确认框（仅在 false -> true 方向调用；默认按钮为取消，防误触/防重入）。
bool ConfirmEnableAutomationNative(HWND ownerHwnd, const std::string& templateLabel) {
    static bool s_confirmDialogOpen = false;
    if (s_confirmDialogOpen) return false;
    ScopedBoolFlag guard(s_confirmDialogOpen);

    // 纵深防御：即使绕过策略层，也不对无效/不可见/最小化 owner 弹模态框。
    if (!IsInteractiveOwnerWindow(ownerHwnd)) return false;
    HWND parent = ownerHwnd;
    const std::wstring wideTemplate = ToWide(templateLabel);

    std::wstring content = TR("Template \"", "模板 “");
    content += wideTemplate;
    content += TR(
        "\" requested enabling the AI assistant automation bridge (local CDP remote debugging on 127.0.0.1).\n\n"
        "When enabled, local processes on this computer can inspect and control foobar2000 WebView2 pages. "
        "Restart foobar2000 for this change to take effect.",
        "” 请求启用「AI 助手互联（自动化）」（在 127.0.0.1 上开启本地 CDP 远程调试）。\n\n"
        "启用后，本机其他进程将能够检查并操控 foobar2000 的 WebView2 页面。"
        "此更改需重启 foobar2000 后生效。");

    const TASKDIALOG_BUTTON buttons[] = {
        {IDYES, TR("Enable", "启用")},
        {IDCANCEL, TR("Cancel", "取消")},
    };
    TASKDIALOGCONFIG config{};
    config.cbSize = sizeof(config);
    config.hwndParent = parent;
    config.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW;
    config.pszWindowTitle = L"WebView2 UI";
    config.pszMainIcon = TD_WARNING_ICON;
    config.pszMainInstruction = TR("Enable AI assistant automation bridge?", "启用 AI 助手互联（自动化）？");
    config.pszContent = content.c_str();
    config.cButtons = static_cast<UINT>(std::size(buttons));
    config.pButtons = buttons;
    config.nDefaultButton = IDCANCEL;

    int selectedButton = IDCANCEL;
    const HRESULT hr = TaskDialogIndirect(&config, &selectedButton, nullptr, nullptr);
    if (SUCCEEDED(hr)) {
        return selectedButton == IDYES;
    }

    std::wstring fallbackText = TR("Enable AI assistant automation bridge?\n\n",
                                   "启用 AI 助手互联（自动化）？\n\n");
    fallbackText += content;
    const int mbResult = MessageBoxW(
        parent, fallbackText.c_str(), L"WebView2 UI",
        MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2);
    return mbResult == IDYES;
}

automation::AutomationDeps MakeAutomationDeps(HWND ownerHwnd) {
    automation::AutomationDeps deps;
    deps.readConfigEnabled = []() { return security_config::IsCdpRemoteEnabled(); };
    deps.readActiveThisProcess = []() { return security_config::IsCdpPortOpenedThisProcess(); };
    deps.writeConfigEnabled = [](bool enabled) { security_config::SetCdpRemoteEnabled(enabled); };
    deps.isOwnerInteractive = [ownerHwnd]() { return IsInteractiveOwnerWindow(ownerHwnd); };
    deps.confirmEnable = [ownerHwnd](const std::string& templateLabel) {
        return ConfirmEnableAutomationNative(ownerHwnd, templateLabel);
    };
    deps.logConsole = [](const std::string& line) { console::print(line.c_str()); };
    deps.saveAuditRecord = [](const std::string& auditJson) {
        try {
            auto store = fb2k::configStore::get();
            if (store.is_valid()) {
                store->setConfigString(automation::kAuditConfigStoreKey, auditJson.c_str());
            }
        } catch (const std::exception& e) {
            console::printf("[WebView2 UI][Security] Failed to persist automation audit record: %s", e.what());
        } catch (...) {
            console::print("[WebView2 UI][Security] Failed to persist automation audit record: unknown exception");
        }
    };
    deps.nowIso8601Utc = []() { return CurrentUtcIso8601(); };
    deps.nowEpochMs = []() { return CurrentEpochMs(); };
    return deps;
}

api::Result<wv::GetAutomationStatusResult> WebviewGetAutomationStatus(
    const wv::GetAutomationStatusParams&, const CallerContext& caller) {
    HWND ownerHwnd = nullptr;
    const automation::CallerAccessInfo access = ResolveAutomationCaller(caller, ownerHwnd);
    return automation::HandleGetAutomationStatus(access, MakeAutomationDeps(ownerHwnd));
}

api::Result<wv::SetAutomationEnabledResult> WebviewSetAutomationEnabled(
    const wv::SetAutomationEnabledParams& params, const CallerContext& caller) {
    HWND ownerHwnd = nullptr;
    const automation::CallerAccessInfo access = ResolveAutomationCaller(caller, ownerHwnd);
    return automation::HandleSetAutomationEnabled(access, params.enabled, MakeAutomationDeps(ownerHwnd));
}

}  // namespace

void RegisterWebviewApi() {
    api::RegisterApi("webview.getSource", WebviewGetSource);
    api::RegisterApi("webview.getAutomationStatus", WebviewGetAutomationStatus);
    api::RegisterApi("webview.setAutomationEnabled", WebviewSetAutomationEnabled);
}
