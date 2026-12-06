#include "pch.h"
#include "../src/webview/WebViewBoundsPolicy.h"

using namespace webview_bounds_policy;

namespace {

// 模拟宿主 controller + 父窗口状态的轻量夹具，验证 WebViewHost 在最小化、
// 隐藏→显示（WM_SHOWWINDOW / WM_WINDOWPOSCHANGED）、外部漂移成 2×2 等序列下：
// 1. 最小化或 0/极小客户区期间绝不向 controller 下发 0×0 / 极小 bounds；
// 2. 恢复/显示时即使尺寸未变也强制重下一次有效 bounds。
class FakeBoundsHostFixture {
public:
    BoundsRect parentClientRect{0, 0, 2121, 1371};
    bool parentVisible = true;
    bool parentMinimized = false;

    bool hasControllerBounds = false;
    BoundsRect controllerBounds{};
    bool controllerVisible = true;
    std::vector<BoundsRect> putBoundsLog;

    BoundsTracker tracker;

    void SetupWebView() {
        tracker.Reset();
        SyncBoundsFromParent(/*force=*/true);
    }

    void Resize(const BoundsRect& bounds) {
        const auto decision = tracker.EvaluateResize(bounds, parentMinimized);
        if (decision.action == BoundsAction::SkipDirty) {
            return;
        }
        ApplyToController(bounds);
    }

    bool SyncBoundsFromParent(bool force) {
        const auto decision = tracker.EvaluateSync(
            parentClientRect,
            parentMinimized,
            hasControllerBounds,
            controllerBounds,
            force);
        if (decision.action == BoundsAction::SkipDirty) {
            return false;
        }
        if (decision.action == BoundsAction::NoOp) {
            return true;
        }
        ApplyToController(decision.target);
        return true;
    }

    void SetVisible(bool visible) {
        controllerVisible = visible;
        if (!visible) {
            tracker.MarkDirty();
        } else {
            SyncBoundsFromParent(/*force=*/true);
        }
    }

    void SetBoundsVisible(bool visible) {
        if (visible) {
            SyncBoundsFromParent(/*force=*/true);
            return;
        }
        if (!tracker.AllowExplicitCollapse(parentMinimized)) {
            return;
        }
        ApplyCollapsedToController();
    }

    void SimulateChromeApply() {
        if (parentVisible && !parentMinimized) {
            SyncBoundsFromParent(/*force=*/true);
        } else {
            tracker.MarkDirty();
        }
    }

    void SimulateWindowPosChanged(bool showWindowFlag) {
        if (!parentMinimized && parentVisible && (showWindowFlag || tracker.IsDirty())) {
            SyncBoundsFromParent(/*force=*/true);
        }
    }

    void SimulateActivateApp() {
        if (!parentMinimized && parentVisible) {
            SyncBoundsFromParent(/*force=*/false);
        }
    }

private:
    void ApplyToController(const BoundsRect& rect) {
        putBoundsLog.push_back(rect);
        controllerBounds = rect;
        hasControllerBounds = true;
        tracker.RecordApplied(rect);
    }

    void ApplyCollapsedToController() {
        const BoundsRect zero{0, 0, 0, 0};
        putBoundsLog.push_back(zero);
        controllerBounds = zero;
        hasControllerBounds = true;
        tracker.RecordCollapsed();
    }
};

}  // namespace

// ==========================================================================
// 有效边界与 nudge 安全判定
// ==========================================================================

TEST(WebViewBoundsPolicyTest, RejectsZeroNegativeAndTinyCollapsedBounds) {
    EXPECT_FALSE(IsValidBounds({0, 0, 0, 0}));
    EXPECT_FALSE(IsValidBounds({0, 0, 1, 1}));
    EXPECT_FALSE(IsValidBounds({0, 0, 2, 2}));
    EXPECT_FALSE(IsValidBounds({0, 0, 3, 3}));
    EXPECT_FALSE(IsValidBounds({0, 0, -1, 100}));
    EXPECT_FALSE(IsValidBounds({0, 0, 2121, 0}));
    EXPECT_FALSE(IsValidBounds({0, 0, 0, 1371}));
    EXPECT_FALSE(IsValidBounds({0, 0, 2121, 2}));
    EXPECT_FALSE(IsValidBounds({0, 0, 2, 1371}));

    EXPECT_TRUE(IsValidBounds({0, 0, kMinValidExtent, kMinValidExtent}));
    EXPECT_TRUE(IsValidBounds({0, 0, 1280, 720}));
    EXPECT_TRUE(IsValidBounds({0, 0, 2121, 1371}));
}

TEST(WebViewBoundsPolicyTest, CanNudgeBoundsRequiresValidWidthAfterSubtractingOne) {
    EXPECT_FALSE(CanNudgeBounds({0, 0, 0, 0}));
    EXPECT_FALSE(CanNudgeBounds({0, 0, 2, 2}));
    EXPECT_FALSE(CanNudgeBounds({0, 0, kMinValidExtent, kMinValidExtent}));
    EXPECT_TRUE(CanNudgeBounds({0, 0, kMinValidExtent + 1, kMinValidExtent}));
    EXPECT_TRUE(CanNudgeBounds({0, 0, 2121, 1371}));
}

// ==========================================================================
// BoundsTracker 状态机单测
// ==========================================================================

TEST(WebViewBoundsPolicyTest, MinimizeSkipsZeroAndStaleResizeAndMarksDirty) {
    BoundsTracker tracker;
    const BoundsRect normal{0, 0, 2121, 1371};

    const auto initial = tracker.EvaluateResize(normal, /*parentMinimized=*/false);
    ASSERT_EQ(initial.action, BoundsAction::Apply);
    tracker.RecordApplied(normal);
    EXPECT_FALSE(tracker.IsDirty());

    const auto onMinZero = tracker.EvaluateResize({0, 0, 0, 0}, /*parentMinimized=*/true);
    EXPECT_EQ(onMinZero.action, BoundsAction::SkipDirty);
    EXPECT_EQ(onMinZero.skipReason, SkipReason::ParentMinimized);
    EXPECT_TRUE(tracker.IsDirty());
    EXPECT_EQ(tracker.LastAppliedBounds(), normal);

    const auto onMinNormal = tracker.EvaluateResize(normal, /*parentMinimized=*/true);
    EXPECT_EQ(onMinNormal.action, BoundsAction::SkipDirty);
    EXPECT_EQ(onMinNormal.skipReason, SkipReason::ParentMinimized);
    EXPECT_TRUE(tracker.IsDirty());
}

TEST(WebViewBoundsPolicyTest, DegenerateBoundsWhileNotMinimizedSkipsAndMarksDirty) {
    BoundsTracker tracker;
    const auto zeroDecision = tracker.EvaluateResize({0, 0, 0, 0}, /*parentMinimized=*/false);
    EXPECT_EQ(zeroDecision.action, BoundsAction::SkipDirty);
    EXPECT_EQ(zeroDecision.skipReason, SkipReason::DegenerateBounds);
    EXPECT_TRUE(tracker.IsDirty());

    const auto tinyDecision = tracker.EvaluateResize({0, 0, 2, 2}, /*parentMinimized=*/false);
    EXPECT_EQ(tinyDecision.action, BoundsAction::SkipDirty);
    EXPECT_EQ(tinyDecision.skipReason, SkipReason::DegenerateBounds);
    EXPECT_TRUE(tracker.IsDirty());
}

TEST(WebViewBoundsPolicyTest, RestoreWithSameSizeStillForcesBoundsReapply) {
    BoundsTracker tracker;
    const BoundsRect normal{0, 0, 2121, 1371};

    tracker.RecordApplied(normal);
    EXPECT_FALSE(tracker.IsDirty());

    // 最小化期间收到 0×0 客户区：跳过并置 dirty。
    const auto skipped = tracker.EvaluateSync(
        {0, 0, 0, 0}, /*parentMinimized=*/true,
        /*hasActualBounds=*/true, normal, /*force=*/false);
    EXPECT_EQ(skipped.action, BoundsAction::SkipDirty);
    EXPECT_TRUE(tracker.IsDirty());

    // 恢复后尺寸与最小化前完全相同，仍必须强制下发一次。
    const auto restored = tracker.EvaluateSync(
        normal, /*parentMinimized=*/false,
        /*hasActualBounds=*/true, normal, /*force=*/false);
    EXPECT_EQ(restored.action, BoundsAction::Apply);
    EXPECT_TRUE(restored.forcedByDirty);
    EXPECT_EQ(restored.target, normal);

    tracker.RecordApplied(restored.target);
    EXPECT_FALSE(tracker.IsDirty());

    // 稳态下再次非强制同步且实际一致时为 NoOp。
    const auto steady = tracker.EvaluateSync(
        normal, /*parentMinimized=*/false,
        /*hasActualBounds=*/true, normal, /*force=*/false);
    EXPECT_EQ(steady.action, BoundsAction::NoOp);

    // 显式 force=true（如 SetVisible(true) / SWP_SHOWWINDOW）仍必须强制下发。
    const auto forced = tracker.EvaluateSync(
        normal, /*parentMinimized=*/false,
        /*hasActualBounds=*/true, normal, /*force=*/true);
    EXPECT_EQ(forced.action, BoundsAction::Apply);
    EXPECT_TRUE(forced.forcedByCaller);
}

TEST(WebViewBoundsPolicyTest, SyncSelfHealsWhenActualControllerCollapsedToTwoByTwo) {
    BoundsTracker tracker;
    const BoundsRect normal{0, 0, 2121, 1371};
    tracker.RecordApplied(normal);
    ASSERT_FALSE(tracker.IsDirty());

    // 即使 tracker 未 dirty，但实际 controller 已漂移成 2×2，sync 必须立即修复。
    const auto repair = tracker.EvaluateSync(
        normal, /*parentMinimized=*/false,
        /*hasActualBounds=*/true, {0, 0, 2, 2}, /*force=*/false);
    EXPECT_EQ(repair.action, BoundsAction::Apply);
    EXPECT_TRUE(repair.forcedByActualMismatch);
    EXPECT_EQ(repair.target, normal);
}

TEST(WebViewBoundsPolicyTest, ExplicitCollapseBlockedWhileMinimizedAndAllowedForOverlay) {
    BoundsTracker tracker;
    EXPECT_FALSE(tracker.AllowExplicitCollapse(/*parentMinimized=*/true));
    EXPECT_TRUE(tracker.IsDirty());

    tracker.RecordApplied({0, 0, 400, 300});
    EXPECT_FALSE(tracker.IsDirty());
    EXPECT_TRUE(tracker.AllowExplicitCollapse(/*parentMinimized=*/false));
    EXPECT_TRUE(tracker.IsDirty());
}

// ==========================================================================
// 端到端夹具：最小化 → 恢复、WM_SHOWWINDOW、启动最小化与 2×2 自愈
// ==========================================================================

TEST(WebViewBoundsHostFixtureTest, MinimizeToRestoreNeverWritesZeroAndReappliesSameSize) {
    FakeBoundsHostFixture host;
    const BoundsRect normal{0, 0, 2121, 1371};
    host.parentClientRect = normal;
    host.SetupWebView();

    ASSERT_EQ(host.putBoundsLog.size(), 1u);
    EXPECT_EQ(host.controllerBounds, normal);

    // 最小化：GetClientRect 变为 0×0，期间发生 Resize(0×0)、ChromeApply、SetVisible(false)、SetBoundsVisible(false)
    host.parentMinimized = true;
    host.parentClientRect = {0, 0, 0, 0};
    host.tracker.MarkDirty();
    host.Resize({0, 0, 0, 0});
    host.SimulateChromeApply();
    host.SetVisible(false);
    host.SetBoundsVisible(false);

    // 最小化期间绝不允许写入任何 0×0 或极小 bounds。
    EXPECT_EQ(host.putBoundsLog.size(), 1u);
    EXPECT_TRUE(host.tracker.IsDirty());
    for (const auto& applied : host.putBoundsLog) {
        EXPECT_TRUE(IsValidBounds(applied));
    }

    // 恢复到与最小化前完全相同的 2121×1371
    host.parentMinimized = false;
    host.parentClientRect = normal;
    host.SetVisible(true);

    EXPECT_EQ(host.putBoundsLog.size(), 2u);
    EXPECT_EQ(host.controllerBounds, normal);
    EXPECT_FALSE(host.tracker.IsDirty());
}

TEST(WebViewBoundsHostFixtureTest, ShowWindowBeforeVisibleBitNeverCollapsesAndRecoversOnWindowPosChanged) {
    FakeBoundsHostFixture host;
    const BoundsRect normal{0, 0, 2121, 1371};
    host.parentClientRect = normal;
    host.SetupWebView();
    ASSERT_EQ(host.putBoundsLog.size(), 1u);

    // 模拟隐藏到托盘后再执行 ShowWindow(SW_SHOW)：
    // WM_SHOWWINDOW(TRUE) 到达时 IsWindowVisible 仍为 false，随后 ApplyResolvedChrome(true) 执行。
    host.parentVisible = false;
    host.SimulateChromeApply();

    // 必须未下发 0×0，仅标记 dirty。
    EXPECT_EQ(host.putBoundsLog.size(), 1u);
    EXPECT_EQ(host.controllerBounds, normal);
    EXPECT_TRUE(host.tracker.IsDirty());

    // 紧接着 ShowWindow 置位 WS_VISIBLE 并发送 WM_WINDOWPOSCHANGED(SWP_SHOWWINDOW)，无 WM_SIZE。
    host.parentVisible = true;
    host.SimulateWindowPosChanged(/*showWindowFlag=*/true);

    EXPECT_EQ(host.putBoundsLog.size(), 2u);
    EXPECT_EQ(host.controllerBounds, normal);
    EXPECT_FALSE(host.tracker.IsDirty());
}

TEST(WebViewBoundsHostFixtureTest, ActivateAppRepairsExternallyCollapsedTwoByTwoViewport) {
    FakeBoundsHostFixture host;
    const BoundsRect normal{0, 0, 2121, 1371};
    host.parentClientRect = normal;
    host.SetupWebView();
    ASSERT_EQ(host.putBoundsLog.size(), 1u);

    // 模拟外部或运行时异常使 controller bounds 塌陷为 2×2
    host.controllerBounds = {0, 0, 2, 2};
    host.SimulateActivateApp();

    EXPECT_EQ(host.putBoundsLog.size(), 2u);
    EXPECT_EQ(host.controllerBounds, normal);
    EXPECT_FALSE(host.tracker.IsDirty());
}

TEST(WebViewBoundsHostFixtureTest, StartupMinimizedDefersInitialBoundsUntilRestore) {
    FakeBoundsHostFixture host;
    host.parentMinimized = true;
    host.parentClientRect = {0, 0, 0, 0};

    host.SetupWebView();
    EXPECT_TRUE(host.putBoundsLog.empty());
    EXPECT_TRUE(host.tracker.IsDirty());

    host.parentMinimized = false;
    host.parentClientRect = {0, 0, 1920, 1080};
    host.SimulateWindowPosChanged(/*showWindowFlag=*/false);

    ASSERT_EQ(host.putBoundsLog.size(), 1u);
    EXPECT_EQ(host.controllerBounds, (BoundsRect{0, 0, 1920, 1080}));
    EXPECT_FALSE(host.tracker.IsDirty());
}

TEST(WebViewBoundsHostFixtureTest, PooledOverlayCollapseRecoversOnNextShow) {
    FakeBoundsHostFixture host;
    const BoundsRect menuRect{0, 0, 280, 420};
    host.parentClientRect = menuRect;
    host.SetupWebView();
    ASSERT_EQ(host.putBoundsLog.size(), 1u);

    // 池化浮层非最小化隐藏：允许显式折叠为 0×0，但必须置 dirty。
    host.parentVisible = false;
    host.SetBoundsVisible(false);
    ASSERT_EQ(host.putBoundsLog.size(), 2u);
    EXPECT_EQ(host.controllerBounds, (BoundsRect{0, 0, 0, 0}));
    EXPECT_TRUE(host.tracker.IsDirty());

    // 下次以相同尺寸显示时必须强制回正为 menuRect。
    host.parentVisible = true;
    host.SetVisible(true);
    ASSERT_EQ(host.putBoundsLog.size(), 3u);
    EXPECT_EQ(host.controllerBounds, menuRect);
    EXPECT_FALSE(host.tracker.IsDirty());
}
