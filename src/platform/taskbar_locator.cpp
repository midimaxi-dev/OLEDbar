#include "platform/taskbar_locator.h"

#include <shellapi.h>

#include <algorithm>

namespace dimmer {
namespace {

// An auto-hidden taskbar leaves a sliver of ~2 px on screen; treat that as hidden.
constexpr LONG kMinVisibleThickness = 4;

bool SameInfo(const TaskbarInfo& a, const TaskbarInfo& b) noexcept {
    return a.hwnd == b.hwnd && a.monitor == b.monitor && EqualRect(&a.windowRect, &b.windowRect) &&
           EqualRect(&a.visibleRect, &b.visibleRect) && EqualRect(&a.monitorRect, &b.monitorRect) &&
           a.primary == b.primary && a.visible == b.visible;
}

TaskbarInfo Describe(HWND hwnd, bool primary) {
    TaskbarInfo info;
    info.hwnd = hwnd;
    info.primary = primary;
    GetWindowRect(hwnd, &info.windowRect);

    info.monitor = MonitorFromWindow(hwnd, primary ? MONITOR_DEFAULTTOPRIMARY : MONITOR_DEFAULTTONEAREST);
    MONITORINFO monitor{sizeof(monitor)};
    if (GetMonitorInfoW(info.monitor, &monitor)) {
        info.monitorRect = monitor.rcMonitor;
    }
    IntersectRect(&info.visibleRect, &info.windowRect, &info.monitorRect);

    const LONG thickness =
        std::min(info.visibleRect.right - info.visibleRect.left, info.visibleRect.bottom - info.visibleRect.top);
    info.visible = IsWindowVisible(hwnd) && thickness > kMinVisibleThickness;
    return info;
}

}  // namespace

bool TaskbarLocator::Refresh() {
    std::vector<TaskbarInfo> next;
    DWORD processId = 0;
    bool autoHide = false;

    if (HWND primary = FindWindowW(L"Shell_TrayWnd", nullptr)) {
        GetWindowThreadProcessId(primary, &processId);
        next.push_back(Describe(primary, true));

        HWND secondary = nullptr;
        while ((secondary = FindWindowExW(nullptr, secondary, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr) {
            DWORD owner = 0;
            GetWindowThreadProcessId(secondary, &owner);
            if (owner == processId) {
                next.push_back(Describe(secondary, false));
            }
        }

        APPBARDATA appBar{sizeof(appBar)};
        autoHide = (SHAppBarMessage(ABM_GETSTATE, &appBar) & ABS_AUTOHIDE) != 0;
    }

    const bool changed = processId != processId_ || autoHide != autoHide_ ||
                         !std::equal(next.begin(), next.end(), taskbars_.begin(), taskbars_.end(), SameInfo);
    taskbars_ = std::move(next);
    processId_ = processId;
    autoHide_ = autoHide;
    return changed;
}

}  // namespace dimmer
