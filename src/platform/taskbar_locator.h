#pragma once

#include <windows.h>

#include <vector>

namespace dimmer {

struct TaskbarInfo {
    HWND hwnd = nullptr;
    HMONITOR monitor = nullptr;
    RECT windowRect{};
    RECT visibleRect{};  // windowRect clipped to its monitor.
    RECT monitorRect{};
    bool primary = false;
    bool visible = false;
};

// Locates the primary taskbar (Shell_TrayWnd) and the taskbars on other displays (Shell_SecondaryTrayWnd).
class TaskbarLocator {
public:
    // Returns true if anything changed since the previous call.
    bool Refresh();
    // The primary taskbar comes first; empty if it wasn't found.
    const std::vector<TaskbarInfo>& Taskbars() const noexcept { return taskbars_; }
    DWORD ProcessId() const noexcept { return processId_; }
    // Auto-hide is a single setting shared by every taskbar.
    bool AutoHide() const noexcept { return autoHide_; }

private:
    std::vector<TaskbarInfo> taskbars_;
    DWORD processId_ = 0;
    bool autoHide_ = false;
};

}  // namespace dimmer
