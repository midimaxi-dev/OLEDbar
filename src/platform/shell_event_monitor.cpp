#include "platform/shell_event_monitor.h"

#include <algorithm>
#include <utility>

namespace dimmer {

ShellEventMonitor* ShellEventMonitor::s_instance = nullptr;

ShellEventMonitor::~ShellEventMonitor() {
    Stop();
}

bool ShellEventMonitor::Start(Callbacks callbacks) {
    callbacks_ = std::move(callbacks);
    s_instance = this;
    foregroundHook_.reset(SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr,
                                          &ShellEventMonitor::OnEvent, 0, 0,
                                          WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS));
    return static_cast<bool>(foregroundHook_);
}

void ShellEventMonitor::WatchTaskbars(std::vector<HWND> taskbars, DWORD processId) {
    taskbars_ = std::move(taskbars);
    if (processId == watchedProcessId_ && (locationHook_ || processId == 0)) {
        return;
    }
    watchedProcessId_ = processId;
    locationHook_.reset();
    lifetimeHook_.reset();
    if (processId != 0) {
        locationHook_.reset(SetWinEventHook(EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE, nullptr,
                                            &ShellEventMonitor::OnEvent, processId, 0, WINEVENT_OUTOFCONTEXT));
        // Covers EVENT_OBJECT_DESTROY, EVENT_OBJECT_SHOW and EVENT_OBJECT_HIDE.
        lifetimeHook_.reset(SetWinEventHook(EVENT_OBJECT_DESTROY, EVENT_OBJECT_HIDE, nullptr,
                                            &ShellEventMonitor::OnEvent, processId, 0, WINEVENT_OUTOFCONTEXT));
    }
}

void ShellEventMonitor::Stop() {
    foregroundHook_.reset();
    locationHook_.reset();
    lifetimeHook_.reset();
    taskbars_.clear();
    watchedProcessId_ = 0;
    if (s_instance == this) {
        s_instance = nullptr;
    }
}

bool ShellEventMonitor::IsTaskbarEvent(DWORD event, HWND hwnd) const {
    if (std::find(taskbars_.begin(), taskbars_.end(), hwnd) != taskbars_.end()) {
        return true;
    }
    if (event != EVENT_OBJECT_SHOW) {
        return false;
    }
    wchar_t className[32]{};
    return GetClassNameW(hwnd, className, ARRAYSIZE(className)) > 0 &&
           wcscmp(className, L"Shell_SecondaryTrayWnd") == 0;
}

void CALLBACK ShellEventMonitor::OnEvent(HWINEVENTHOOK, DWORD event, HWND hwnd, LONG objectId, LONG childId, DWORD,
                                         DWORD) {
    ShellEventMonitor* self = s_instance;
    if (!self) {
        return;
    }
    if (event == EVENT_SYSTEM_FOREGROUND) {
        if (self->callbacks_.foregroundChanged) {
            self->callbacks_.foregroundChanged(hwnd);
        }
    } else if (objectId == OBJID_WINDOW && childId == CHILDID_SELF && self->IsTaskbarEvent(event, hwnd)) {
        if (self->callbacks_.taskbarChanged) {
            self->callbacks_.taskbarChanged();
        }
    }
}

}  // namespace dimmer
