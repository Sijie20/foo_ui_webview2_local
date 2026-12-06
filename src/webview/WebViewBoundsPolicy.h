#pragma once

// ==========================================================================
// WebView2 bounds 保护与恢复策略（纯逻辑层，不依赖 WebView2 / Win32 头文件）
//
// 背景（rc4-webview-bounds-collapse）：
// 1. 窗口最小化时 GetClientRect 返回 0×0，或隐藏/WM_SHOWWINDOW 尚未置位
//    WS_VISIBLE 时被 chrome 刷新路径误下发 SetBoundsVisible(false) → {0,0,0,0}。
//    WebView2/Chromium 会把 0×0 controller bounds 夹紧成 2×2 视口，页面保持
//    visibilityState="visible" 且 rAF 正常，但画面整窗变灰/空帧，Page.reload 无效，
//    直到发生一次真实的 WM_SIZE 才回正。
// 2. 最小化或客户区为 0/极小时必须跳过 put_Bounds 并标记 dirty；恢复/显示时即使
//    目标尺寸与上次记录相同也必须强制重下一次，并可在 controller 实际 bounds 偏离
//    客户区时自愈。
// ==========================================================================

namespace webview_bounds_policy {

// 有效 WebView 视口的最小物理边长（px）。
// 0×0 / 1×1 / 2×2（Chromium 0×0 夹紧值）/ 3×3 均视为塌陷/退化边界，禁止下发。
inline constexpr long kMinValidExtent = 4;

struct BoundsRect {
    long left = 0;
    long top = 0;
    long right = 0;
    long bottom = 0;

    constexpr long Width() const noexcept { return right - left; }
    constexpr long Height() const noexcept { return bottom - top; }
    constexpr bool operator==(const BoundsRect&) const noexcept = default;
};

constexpr bool IsValidBounds(const BoundsRect& rect) noexcept {
    return rect.Width() >= kMinValidExtent && rect.Height() >= kMinValidExtent;
}

// 1px nudge（right - 1）后仍必须保持有效尺寸，避免把窄矩形减到负数或塌陷区间。
constexpr bool CanNudgeBounds(const BoundsRect& rect) noexcept {
    return (rect.Width() - 1) >= kMinValidExtent && rect.Height() >= kMinValidExtent;
}

enum class BoundsAction {
    Apply,      // 应下发 controller->put_Bounds + DComp SetClip
    SkipDirty,  // 父窗口最小化或目标边界为空/极小：跳过下发并标记 dirty
    NoOp,       // 边界已同步、未 dirty 且 controller 实际边界与客户区一致
};

enum class SkipReason {
    None,
    ParentMinimized,
    DegenerateBounds,
};

struct BoundsDecision {
    BoundsAction action = BoundsAction::NoOp;
    SkipReason skipReason = SkipReason::None;
    bool forcedByDirty = false;
    bool forcedByActualMismatch = false;
    bool forcedByCaller = false;
    BoundsRect target{};
};

class BoundsTracker {
public:
    constexpr bool IsDirty() const noexcept { return dirty_; }
    constexpr bool HasAppliedBounds() const noexcept { return hasApplied_; }
    constexpr BoundsRect LastAppliedBounds() const noexcept { return lastApplied_; }

    constexpr void MarkDirty() noexcept { dirty_ = true; }

    // 显式折叠非最小化浮层/DUI 编辑态为 {0,0,0,0} 时登记 dirty，
    // 确保下次恢复/显示必定重新下发完整客户区 bounds。
    constexpr void RecordCollapsed() noexcept {
        dirty_ = true;
    }

    constexpr void RecordApplied(const BoundsRect& rect) noexcept {
        lastApplied_ = rect;
        hasApplied_ = true;
        dirty_ = false;
    }

    constexpr void Reset() noexcept {
        lastApplied_ = {};
        hasApplied_ = false;
        dirty_ = false;
    }

    // 评估一次 Resize(bounds) 调用：
    // - 父窗口最小化或目标尺寸为空/极小时跳过下发并标记 dirty；
    // - 目标有效时始终返回 Apply（不因与上次记录相同而去重，保留显式 resize/nudge 语义）。
    constexpr BoundsDecision EvaluateResize(
        const BoundsRect& requested,
        bool parentMinimized) noexcept {
        if (parentMinimized) {
            dirty_ = true;
            return {BoundsAction::SkipDirty, SkipReason::ParentMinimized, false, false, false, requested};
        }
        if (!IsValidBounds(requested)) {
            dirty_ = true;
            return {BoundsAction::SkipDirty, SkipReason::DegenerateBounds, false, false, false, requested};
        }
        const bool wasDirty = dirty_;
        return {BoundsAction::Apply, SkipReason::None, wasDirty, false, false, requested};
    }

    // 评估一次按父窗口客户区同步 bounds 的请求（用于恢复/显示/激活兜底）：
    // - 父窗口最小化或客户区为空/极小时跳过下发并标记 dirty；
    // - 只要 force、dirty、首次下发、与上次记录不同、或 controller 实际 bounds 与客户区不一致
    //   （含外部/运行时漂移成 0×0 / 2×2），就必须返回 Apply 强制重下。
    constexpr BoundsDecision EvaluateSync(
        const BoundsRect& clientRect,
        bool parentMinimized,
        bool hasActualBounds,
        const BoundsRect& actualBounds,
        bool force) noexcept {
        if (parentMinimized) {
            dirty_ = true;
            return {BoundsAction::SkipDirty, SkipReason::ParentMinimized, false, false, force, clientRect};
        }
        if (!IsValidBounds(clientRect)) {
            dirty_ = true;
            return {BoundsAction::SkipDirty, SkipReason::DegenerateBounds, false, false, force, clientRect};
        }
        const bool actualMismatch =
            !hasActualBounds || actualBounds != clientRect || !IsValidBounds(actualBounds);
        const bool trackedMismatch = !hasApplied_ || lastApplied_ != clientRect;
        if (force || dirty_ || actualMismatch || trackedMismatch) {
            return {BoundsAction::Apply, SkipReason::None, dirty_, actualMismatch, force, clientRect};
        }
        return {BoundsAction::NoOp, SkipReason::None, false, false, false, clientRect};
    }

    // 评估 SetBoundsVisible(false) 是否允许写入 {0,0,0,0}：
    // 最小化期间严禁写入 0×0（仅标记 dirty）；非最小化的显式折叠（DUI 编辑态、
    // 池化菜单浮层 SW_HIDE 后）放行并标记 dirty 以便下次显示必恢复。
    constexpr bool AllowExplicitCollapse(bool parentMinimized) noexcept {
        dirty_ = true;
        return !parentMinimized;
    }

private:
    BoundsRect lastApplied_{};
    bool hasApplied_ = false;
    bool dirty_ = false;
};

}  // namespace webview_bounds_policy
