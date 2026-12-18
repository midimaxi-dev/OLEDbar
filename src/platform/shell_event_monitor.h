#pragma once

#include <windows.h>

#include <functional>
#include <vector>

#include "platform/win_util.h"

namespace dimmer {

// Out-of-context WinEvent hooks: foreground changes (all processes) and taskbar changes (explorer only).
// Only one instance may be started at a time.
class ShellEventMonitor {
public:
    struct Callbacks {
        std::function<void(HWND)> foregroundChanged;
        // A watched taskbar moved, was shown/hidden/destroyed, or a new secondary taskbar appeared.
        std::function<void()> taskbarChanged;
    };

    ShellEventMonitor() = default;
    ~ShellEventMonitor();
    ShellEventMonitor(const ShellEventMonitor&) = delete;
    ShellEventMonitor& operator=(const ShellEventMonitor&) = delete;

    bool Start(Callbacks callbacks);
    void WatchTaskbars(std::vector<HWND> taskbars, DWORD processId);
    void Stop();

private:
    static void CALLBACK OnEvent(HWINEVENTHOOK hook, DWORD event, HWND hwnd, LONG objectId, LONG childId,
                                 DWORD threadId, DWORD timeMs);
    bool IsTaskbarEvent(DWORD event, HWND hwnd) const;

    static ShellEventMonitor* s_instance;

    Callbacks callbacks_;
    unique_wineventhook foregroundHook_;
    unique_wineventhook locationHook_;
    unique_wineventhook lifetimeHook_;
    std::vector<HWND> taskbars_;
    DWORD watchedProcessId_ = 0;
};

}  // namespace dimmer
