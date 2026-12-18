#include "app/app_host.h"

#include <shellapi.h>
#include <windowsx.h>
#include <wtsapi32.h>
#include <commctrl.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "platform/desktop_icons.h"
#include "platform/log.h"
#include "platform/startup.h"
#include "platform/win_util.h"
#include "version.h"

namespace dimmer {
namespace {

constexpr const wchar_t* kWindowClass = AppHost::kWindowClassName;
constexpr UINT kTrayMessage = WM_APP + 1;
constexpr UINT kAppBarMessage = WM_APP + 2;

constexpr UINT_PTR kTimerPointer = 1;
constexpr UINT_PTR kTimerAnimate = 2;
constexpr UINT_PTR kTimerDeadline = 3;
constexpr UINT_PTR kTimerGuard = 4;
constexpr UINT_PTR kTimerPause = 5;
constexpr UINT_PTR kTimerSettings = 6;
constexpr UINT_PTR kTimerPreview = 7;
constexpr UINT_PTR kTimerTrim = 8;

constexpr UINT kPointerThrottleMs = 30;
constexpr UINT kAnimationFrameMs = 16;
// Cursor/z-order/fullscreen polling: fast while hovering (to notice leaving), slow while dimmed.
constexpr UINT kGuardHoverMs = 250;
constexpr UINT kGuardDimmedMs = 1000;
// Editors often save in several steps (truncate, write, rename); wait for them to finish.
constexpr UINT kSettingsDebounceMs = 300;
// How long the dim-level preview stays visible after the slider last moved.
constexpr UINT kPreviewMs = 1500;
// Trim the working set once things settle after startup or after the settings panel closes.
constexpr UINT kTrimDelayMs = 5000;
constexpr DWORD kUpdateWaitFallbackMs = 1000;
constexpr ULONGLONG kTicksPerMs = 10'000;  // FILETIME units are 100 ns.

constexpr int kHotkeyDesktopIcons = 1;
static_assert(Hotkey::kAlt == MOD_ALT && Hotkey::kCtrl == MOD_CONTROL && Hotkey::kShift == MOD_SHIFT);

// GUID_SESSION_DISPLAY_STATUS; defined locally to avoid INITGUID.
constexpr GUID kSessionDisplayStatus = {0x2B84C20E, 0xAD23, 0x4DDF, {0x93, 0xDB, 0x05, 0xFF, 0xBD, 0x7E, 0xFC, 0xA5}};

enum MenuCommand : UINT {
    kCmdPause15 = 100,
    kCmdPause60,
    kCmdPauseUntilResumed,
    kCmdResume,
    kCmdDimNow,
    kCmdToggleDesktopIcons,
    kCmdSettings,
    kCmdOpenLog,
    kCmdAbout,
    kCmdExit,
};

bool DialogControlsReady() {
    // comctl32 remains delay-loaded until a dialog is first opened.
    static const bool ready = [] {
        INITCOMMONCONTROLSEX init{sizeof(init),
                                  ICC_BAR_CLASSES | ICC_UPDOWN_CLASS | ICC_HOTKEY_CLASS | ICC_LINK_CLASS};
        return InitCommonControlsEx(&init) != FALSE;
    }();
    return ready;
}

const wchar_t* UpdateOutcomeName(UpdateOutcome outcome) noexcept {
    switch (outcome) {
    case UpdateOutcome::Available:
        return L"update available";
    case UpdateOutcome::UpToDate:
        return L"up to date";
    case UpdateOutcome::NewerThanRelease:
        return L"newer than latest release";
    case UpdateOutcome::ConnectionError:
        return L"connection error";
    case UpdateOutcome::HttpError:
        return L"HTTP error";
    case UpdateOutcome::InvalidRelease:
        return L"invalid release";
    case UpdateOutcome::ResponseTooLarge:
        return L"response too large";
    case UpdateOutcome::InternalError:
        return L"internal error";
    }
    return L"unknown error";
}

constexpr const wchar_t* kShellUiProcesses[] = {
    L"StartMenuExperienceHost.exe",
    L"SearchHost.exe",
    L"ShellExperienceHost.exe",
    L"ShellHost.exe",
};

bool IsShellUiProcess(std::wstring_view image) {
    return std::any_of(std::begin(kShellUiProcesses), std::end(kShellUiProcesses),
                       [image](const wchar_t* name) { return EqualsIgnoreCase(image, name); });
}

void* AsPointer(HWND hwnd) noexcept {
    return static_cast<void*>(hwnd);
}

SYSTEMTIME LocalTimeAfterMinutes(UINT minutes) {
    SYSTEMTIME now{};
    GetLocalTime(&now);
    FILETIME fileTime{};
    SystemTimeToFileTime(&now, &fileTime);
    ULARGE_INTEGER ticks{};
    ticks.LowPart = fileTime.dwLowDateTime;
    ticks.HighPart = fileTime.dwHighDateTime;
    ticks.QuadPart += static_cast<ULONGLONG>(minutes) * 60'000ULL * kTicksPerMs;
    fileTime.dwLowDateTime = ticks.LowPart;
    fileTime.dwHighDateTime = ticks.HighPart;
    SYSTEMTIME end{};
    FileTimeToSystemTime(&fileTime, &end);
    return end;
}

// UTC wall clock in FILETIME units; unlike timers it keeps counting during sleep.
ULONGLONG UtcNowTicks() {
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    ULARGE_INTEGER ticks{};
    ticks.LowPart = now.dwLowDateTime;
    ticks.HighPart = now.dwHighDateTime;
    return ticks.QuadPart;
}

}  // namespace

int AppHost::Run(HINSTANCE instance) {
    instance_ = instance;
    if (!Initialize()) {
        log::Info(L"Initialization failed");
        if (hwnd_) {
            DestroyWindow(hwnd_);
        }
        Shutdown();
        return 1;
    }

    // Also wakes for settings changes and a user-initiated update check.
    for (;;) {
        std::array<HANDLE, 2> handles{};
        DWORD handleCount = 0;
        const HANDLE change = settingsStore_.ChangeEvent();
        const DWORD changeIndex = change ? handleCount++ : MAXDWORD;
        if (change) {
            handles[changeIndex] = change;
        }
        const HANDLE completion = updateWaitFallback_ ? nullptr : updateChecker_.CompletionEvent();
        const DWORD completionIndex = completion ? handleCount++ : MAXDWORD;
        if (completion) {
            handles[completionIndex] = completion;
        }
        const DWORD timeout = updateChecker_.Running() ? kUpdateWaitFallbackMs : INFINITE;
        const DWORD wait = MsgWaitForMultipleObjectsEx(handleCount, handleCount ? handles.data() : nullptr, timeout,
                                                       QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (change && wait == WAIT_OBJECT_0 + changeIndex) {
            settingsStore_.Rearm();
            SetTimer(hwnd_, kTimerSettings, kSettingsDebounceMs, nullptr);
            continue;
        }
        if (wait == WAIT_FAILED) {
            log::Info(L"Message wait failed ({})", GetLastError());
            if (change) {
                settingsStore_.StopWatching();
                log::Info(L"Settings live reload disabled");
            }
            if (completion) {
                updateWaitFallback_ = true;
            }
        }
        if ((completion && wait == WAIT_OBJECT_0 + completionIndex) || wait == WAIT_TIMEOUT) {
            FinishUpdateCheck();
        }
        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            if (message.message == WM_QUIT) {
                Shutdown();
                return static_cast<int>(message.wParam);
            }
            if ((aboutDialog_.Hwnd() && IsDialogMessageW(aboutDialog_.Hwnd(), &message)) ||
                (settingsDialog_.Hwnd() && IsDialogMessageW(settingsDialog_.Hwnd(), &message))) {
                continue;
            }
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
}

bool AppHost::Initialize() {
    WNDCLASSEXW windowClass{sizeof(windowClass)};
    windowClass.lpfnWndProc = &AppHost::WndProc;
    windowClass.hInstance = instance_;
    windowClass.lpszClassName = kWindowClass;
    if (!RegisterClassExW(&windowClass)) {
        log::Info(L"RegisterClassExW failed: {}", GetLastError());
        return false;
    }
    // Hidden top-level (not message-only) window so broadcasts like TaskbarCreated and WM_DISPLAYCHANGE arrive.
    if (!CreateWindowExW(WS_EX_TOOLWINDOW, kWindowClass, L"OLEDbar", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr,
                         instance_, this)) {
        log::Info(L"CreateWindowExW failed: {}", GetLastError());
        return false;
    }

    taskbarCreatedMessage_ = RegisterWindowMessageW(L"TaskbarCreated");
    ChangeWindowMessageFilterEx(hwnd_, taskbarCreatedMessage_, MSGFLT_ALLOW, nullptr);
    showSettingsMessage_ = RegisterWindowMessageW(kShowSettingsMessageName);
    ChangeWindowMessageFilterEx(hwnd_, showSettingsMessage_, MSGFLT_ALLOW, nullptr);

    if (startup::RefreshPath()) {
        log::Info(L"Run-at-startup entry updated to this EXE's location");
    }

    overlays_.emplace_back();
    if (!overlays_.front().Create(instance_)) {
        log::Info(L"Overlay creation failed: {}", GetLastError());
        return false;
    }

    rawInputActive_ = pointer_.Register(hwnd_);
    if (!rawInputActive_) {
        log::Info(L"Raw input registration failed ({}); using polling only", GetLastError());
    }

    shell_.Start(ShellEventMonitor::Callbacks{
        .foregroundChanged =
            [this](HWND foreground) {
                OnForeground(foreground);
                Sync();
            },
        .taskbarChanged =
            [this] {
                RefreshTaskbar(L"taskbar change");
                Sync();
            },
    });

    RegisterAppBar();
    UpdateTray();
    if (!tray_.Add(hwnd_, kTrayMessage)) {
        log::Info(L"Tray icon could not be added");
    }

    RefreshTaskbar(L"startup");
    if (!settingsStore_.Initialize()) {
        log::Info(L"Settings file unavailable ({}); using defaults", GetLastError());
    }
    ReloadSettings(true);

    // Registration immediately delivers the current display state, so the taskbar must be known by now.
    sessionNotifications_ = WTSRegisterSessionNotification(hwnd_, NOTIFY_FOR_THIS_SESSION) != FALSE;
    powerNotify_ = RegisterPowerSettingNotification(hwnd_, &kSessionDisplayStatus, DEVICE_NOTIFY_WINDOW_HANDLE);
    if (!sessionNotifications_ || !powerNotify_) {
        log::Info(L"Session/power notifications: session={} display={}", sessionNotifications_,
                  powerNotify_ != nullptr);
    }

    OnForeground(GetForegroundWindow());
    Sync();
    SetTimer(hwnd_, kTimerTrim, kTrimDelayMs, nullptr);
    tray_.Notify(L"OLEDbar is running",
                 std::format(L"The taskbar dims after {} s without mouse activity, even while hovered. Click the OLEDbar icon in "
                             L"the system tray (it may be behind ^) for settings.",
                             settings_.idleTimeoutSeconds),
                 false);
    return true;
}

void AppHost::Shutdown() {
    if (shutDown_) {
        return;
    }
    shutDown_ = true;
    aboutDialog_.Close();
    settingsDialog_.Close();
    SetDesktopIconsHotkey(Hotkey{});
    tray_.Remove();
    UnregisterAppBar();
    shell_.Stop();
    pointer_.Unregister();
    settingsStore_.StopWatching();
    if (sessionNotifications_) {
        WTSUnRegisterSessionNotification(hwnd_);
        sessionNotifications_ = false;
    }
    if (powerNotify_) {
        UnregisterPowerSettingNotification(powerNotify_);
        powerNotify_ = nullptr;
    }
    for (OverlayWindow& overlay : overlays_) {
        overlay.SetOpacity(0.0);
    }
    log::Info(L"Shutdown");
}

void AppHost::ReloadSettings(bool startup) {
    SettingsStore::LoadResult result = settingsStore_.Load();
    for (const std::wstring& message : result.messages) {
        log::Info(L"Settings: {}", message);
    }
    if (result.settings) {
        ApplySettings(*result.settings);
    }
    if (result.messages.empty()) {
        return;
    }

    std::wstring text;
    if (!result.settings) {
        text = startup ? L"settings.json has an error; using defaults." : L"settings.json has an error; keeping previous settings.";
    }
    text += (text.empty() ? L"" : L" ") + result.messages.front();
    if (result.messages.size() > 1) {
        text += std::format(L" (+{} more, see log)", result.messages.size() - 1);
    }
    tray_.Notify(L"OLEDbar settings", text, true);
}

void AppHost::ApplySettings(const Settings& settings) {
    settings_ = settings;
    log::SetDebugEnabled(settings_.debugLogging);
    UpdateTaskbarStates();
    UpdateOverlays();
    for (TaskbarDimmingState& state : taskbarStates_) {
        state.machine.SetPolicy(ToPolicy(settings_));
    }
    for (OverlayWindow& overlay : overlays_) {
        if (!overlay.SetExcludeFromCapture(settings_.excludeFromCapture)) {
            log::Info(L"Capture exclusion could not be changed ({})", GetLastError());
        }
    }
    if (!settings_.wakeOnShellUi) {
        shellUiActive_ = false;
    }
    RecomputeSuppression();
    UpdateHover();
    UpdateTray();
    if (!SetDesktopIconsHotkey(settings_.toggleDesktopIconsHotkey)) {
        tray_.Notify(L"OLEDbar shortcut unavailable",
                     std::format(L"{} is already used by another app. Choose a different shortcut in Settings.",
                                 Widen(FormatHotkey(settings_.toggleDesktopIconsHotkey))),
                     true);
    }
    log::Info(L"Settings applied: enabled={} idle={}s redim={}s dim={}% fadeToDim={}ms fadeToWake={}ms "
              L"taskbarFocus={} shellUi={} dimAllDisplays={} hideInFullscreen={} excludeFromCapture={} logLevel={} "
              L"desktopIconsHotkey=\"{}\"",
              settings_.enabled, settings_.idleTimeoutSeconds, settings_.redimDelaySeconds,
              settings_.dimLevelPercent, settings_.fadeToDimMs, settings_.fadeToWakeMs,
              settings_.wakeOnTaskbarFocus, settings_.wakeOnShellUi, settings_.dimAllDisplays, settings_.hideInFullscreen,
              settings_.excludeFromCapture, settings_.debugLogging ? L"debug" : L"info",
              Widen(FormatHotkey(settings_.toggleDesktopIconsHotkey)));
    Sync();
}

bool AppHost::SetDesktopIconsHotkey(const Hotkey& hotkey) {
    if (hotkey == registeredHotkey_) {
        return true;
    }
    if (registeredHotkey_.IsSet()) {
        UnregisterHotKey(hwnd_, kHotkeyDesktopIcons);
        registeredHotkey_ = {};
    }
    if (!hotkey.IsSet()) {
        return true;
    }
    // MOD_NOREPEAT: holding the keys down toggles once, not repeatedly.
    if (!RegisterHotKey(hwnd_, kHotkeyDesktopIcons, hotkey.modifiers | MOD_NOREPEAT, hotkey.key)) {
        log::Info(L"Shortcut {} could not be registered ({})", Widen(FormatHotkey(hotkey)), GetLastError());
        return false;
    }
    registeredHotkey_ = hotkey;
    return true;
}

void AppHost::OnToggleDesktopIcons(const wchar_t* source) {
    if (ToggleDesktopIcons()) {
        log::Info(L"Desktop icons toggled ({})", source);
    } else {
        log::Info(L"Desktop icons could not be toggled ({}): {}", source, GetLastError());
    }
}

void AppHost::Pause(PauseMode mode, UINT minutes) {
    pause_ = mode;
    KillTimer(hwnd_, kTimerPause);
    if (mode == PauseMode::Timed) {
        pauseEnd_ = LocalTimeAfterMinutes(minutes);
        pauseEndTicks_ = UtcNowTicks() + static_cast<ULONGLONG>(minutes) * 60'000ULL * kTicksPerMs;
        SetTimer(hwnd_, kTimerPause, minutes * 60'000, nullptr);
        log::Info(L"Paused for {} min (until {:02}:{:02})", minutes, pauseEnd_.wHour, pauseEnd_.wMinute);
    } else {
        log::Info(L"Paused until resumed");
    }
    RecomputeSuppression();
    UpdateTray();
    Sync();
}

void AppHost::Resume() {
    KillTimer(hwnd_, kTimerPause);
    pause_ = PauseMode::None;
    log::Info(L"Resumed");
    RecomputeSuppression();
    UpdateTray();
    Sync();
}

void AppHost::TurnDimmingOn() {
    Settings settings = settings_;
    settings.enabled = true;
    if (!settingsStore_.Save(settings)) {
        log::Info(L"Saving settings failed ({}); dimming is on until OLEDbar restarts", GetLastError());
    }
    ApplySettings(settings);
}

void AppHost::UpdateTray() {
    const bool active = pause_ == PauseMode::None && settings_.enabled;
    std::wstring tip;
    if (!settings_.enabled) {
        tip = L"OLEDbar - off (right-click and choose Resume)";
    } else if (pause_ == PauseMode::Timed) {
        tip = std::format(L"OLEDbar - paused until {:02}:{:02}", pauseEnd_.wHour, pauseEnd_.wMinute);
    } else if (pause_ == PauseMode::UntilResumed) {
        tip = L"OLEDbar - paused";
    } else {
        tip = std::format(L"OLEDbar - dims to {}% after {}s", 100.0 - settings_.dimLevelPercent,
                          settings_.idleTimeoutSeconds);
    }
    const int size = GetSystemMetricsForDpi(SM_CXSMICON, GetDpiForSystem());
    tray_.Update(CreateStatusIcon(size, IsTaskbarLight(), active), tip);
}

void AppHost::ShowSettings() {
    log::Debug(L"Settings panel requested");
    if (!DialogControlsReady()) {
        log::Info(L"Common controls could not be initialized");
    }
    const bool shown = settingsDialog_.Show(instance_, settings_, startup::IsEnabled(),
                         SettingsDialog::Callbacks{
                             .apply = [this](const Settings& settings, bool runAtStartup) {
                                 return ApplyFromDialog(settings, runAtStartup);
                             },
                             .preview =
                                 [this](double dimLevel) {
                                     previewLevel_ = dimLevel;
                                     SetTimer(hwnd_, kTimerPreview, kPreviewMs, nullptr);
                                     Sync();
                                 },
                             .openFile = [this] { OpenFile(settingsStore_.Path()); },
                             .showAbout = [this] { ShowAbout(); },
                             .closed =
                                 [this] {
                                     KillTimer(hwnd_, kTimerPreview);
                                     previewLevel_.reset();
                                     SetTimer(hwnd_, kTimerTrim, kTrimDelayMs, nullptr);
                                     Sync();
                                 },
                         });
    if (!shown) {
        log::Info(L"Settings panel could not be opened ({})", GetLastError());
    }
}

void AppHost::ShowAbout() {
    if (!DialogControlsReady()) {
        log::Info(L"Common controls could not be initialized for About");
        MessageBoxW(hwnd_, L"Could not open About because Windows common controls are unavailable.", L"OLEDbar",
                    MB_OK | MB_ICONERROR);
        return;
    }
    if (!aboutDialog_.Show(instance_, hwnd_, updateChecker_.Running(), lastUpdateResult_,
                           [this] { CheckForUpdates(); })) {
        log::Info(L"About dialog could not be opened ({})", GetLastError());
        MessageBoxW(hwnd_, L"Could not open the About dialog. See the log for details.", L"OLEDbar",
                    MB_OK | MB_ICONERROR);
    }
}

void AppHost::CheckForUpdates() {
    if (updateChecker_.Running()) {
        return;
    }
    log::Info(L"Update check requested");
    constexpr Version current{OLEDBAR_VERSION_MAJOR, OLEDBAR_VERSION_MINOR, OLEDBAR_VERSION_PATCH};
    DWORD error = ERROR_SUCCESS;
    if (!updateChecker_.Start(current,
                              [] {
                                  return HttpsGet(L"api.github.com", L"/repos/midimaxi-dev/OLEDbar/releases/latest",
                                                  L"OLEDbar/" OLEDBAR_VERSION_WSTRING);
                              },
                              error)) {
        log::Info(L"Could not start update check ({})", error);
        lastUpdateResult_ = UpdateCheckResult{.outcome = UpdateOutcome::InternalError, .systemError = error};
        aboutDialog_.SetResult(*lastUpdateResult_);
        return;
    }
    updateWaitFallback_ = false;
    lastUpdateResult_.reset();
    aboutDialog_.SetChecking();
}

void AppHost::FinishUpdateCheck() {
    const auto result = updateChecker_.TakeResult();
    if (!result) {
        return;
    }
    const std::wstring latest = result->latest
                                    ? std::format(L"{}.{}.{}", result->latest->major, result->latest->minor,
                                                  result->latest->patch)
                                    : L"-";
    log::Info(L"Update check: {} (latest={}, HTTP={}, error={})", UpdateOutcomeName(result->outcome), latest,
              result->httpStatus, result->systemError);
    lastUpdateResult_ = *result;
    updateWaitFallback_ = false;
    aboutDialog_.SetResult(*result);
}

bool AppHost::ApplyFromDialog(const Settings& dialogSettings, bool runAtStartup) {
    // The panel has no control for `enabled`; keep the current value (set in settings.json or by tray Resume).
    Settings settings = dialogSettings;
    settings.enabled = settings_.enabled;
    // Claim the shortcut first, so a conflict keeps the dialog open and nothing is saved.
    if (!SetDesktopIconsHotkey(settings.toggleDesktopIconsHotkey)) {
        SetDesktopIconsHotkey(settings_.toggleDesktopIconsHotkey);
        MessageBoxW(settingsDialog_.Hwnd(),
                    std::format(L"{} is already used by another app. Choose a different shortcut.",
                                Widen(FormatHotkey(settings.toggleDesktopIconsHotkey)))
                        .c_str(),
                    L"OLEDbar", MB_OK | MB_ICONWARNING);
        return false;
    }
    if (!settingsStore_.Save(settings)) {
        log::Info(L"Saving settings failed ({})", GetLastError());
        SetDesktopIconsHotkey(settings_.toggleDesktopIconsHotkey);
        MessageBoxW(settingsDialog_.Hwnd(), (L"Could not save " + settingsStore_.Path()).c_str(), L"OLEDbar",
                    MB_OK | MB_ICONERROR);
        return false;
    }
    log::Info(L"Settings saved from the settings panel");
    ApplySettings(settings);

    if (runAtStartup != startup::IsEnabled()) {
        if (!startup::SetEnabled(runAtStartup)) {
            log::Info(L"Changing run at startup failed ({})", GetLastError());
            MessageBoxW(settingsDialog_.Hwnd(), L"Could not change the \"Start OLEDbar when I sign in\" setting.",
                        L"OLEDbar", MB_OK | MB_ICONERROR);
            return false;
        }
        log::Info(L"Run at startup: {}", runAtStartup);
    }
    return true;
}

void AppHost::OpenFile(const std::wstring& path) {
    if (path.empty()) {
        return;
    }
    const auto result = reinterpret_cast<INT_PTR>(
        ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
    // No app associated with the extension: fall back to Notepad.
    if (result <= 32) {
        const std::wstring quoted = L"\"" + path + L"\"";
        ShellExecuteW(nullptr, L"open", L"notepad.exe", quoted.c_str(), nullptr, SW_SHOWNORMAL);
    }
}

void AppHost::RegisterAppBar() {
    // Registered without ABM_SETPOS so no screen space is reserved; used only for ABN_FULLSCREENAPP.
    APPBARDATA data{sizeof(data)};
    data.hWnd = hwnd_;
    data.uCallbackMessage = kAppBarMessage;
    appBarRegistered_ = SHAppBarMessage(ABM_NEW, &data) != 0;
    log::Info(L"AppBar registration: {}", appBarRegistered_);
}

void AppHost::UnregisterAppBar() {
    if (!appBarRegistered_) {
        return;
    }
    APPBARDATA data{sizeof(data)};
    data.hWnd = hwnd_;
    SHAppBarMessage(ABM_REMOVE, &data);
    appBarRegistered_ = false;
}

LRESULT CALLBACK AppHost::WndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        auto* host = static_cast<AppHost*>(create->lpCreateParams);
        host->hwnd_ = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(host));
    }
    auto* host = reinterpret_cast<AppHost*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (host && host->hwnd_ == hwnd) {
        return host->HandleMessage(message, wParam, lParam);
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

LRESULT AppHost::HandleMessage(UINT message, WPARAM wParam, LPARAM lParam) {
    if (showSettingsMessage_ != 0 && message == showSettingsMessage_) {
        ShowSettings();
        return 0;
    }
    if (taskbarCreatedMessage_ != 0 && message == taskbarCreatedMessage_) {
        log::Info(L"TaskbarCreated: explorer restarted");
        UpdateTray();
        tray_.Readd();
        UnregisterAppBar();
        RegisterAppBar();
        fullscreenNotified_ = false;
        RefreshTaskbar(L"TaskbarCreated");
        Sync();
        return 0;
    }

    switch (message) {
    case WM_INPUT:
        ++rawInputEvents_;
        // While the taskbar auto-hides OLEDbar is paused, so pointer tracking is idle too.
        if (taskbar_.AutoHide()) {
            break;
        }
        if (PointerMonitor::HasButtonActivity(reinterpret_cast<HRAWINPUT>(lParam))) {
            UpdateHover(true);
            Sync();
        }
        // Trailing-edge throttle: the latest cursor position is evaluated once per interval.
        if (!pointerTimerArmed_) {
            SetTimer(hwnd_, kTimerPointer, kPointerThrottleMs, nullptr);
            pointerTimerArmed_ = true;
        }
        break;

    case WM_TIMER:
        OnTimer(static_cast<UINT_PTR>(wParam));
        return 0;

    case WM_HOTKEY:
        if (wParam == kHotkeyDesktopIcons) {
            OnToggleDesktopIcons(L"shortcut");
        }
        return 0;

    case kTrayMessage:
        switch (LOWORD(lParam)) {
        case NIN_SELECT:
        case NIN_KEYSELECT:
            ShowSettings();
            break;
        case WM_CONTEXTMENU:
            ShowTrayMenu(POINT{GET_X_LPARAM(wParam), GET_Y_LPARAM(wParam)});
            break;
        default:
            break;
        }
        return 0;

    case kAppBarMessage:
        switch (static_cast<UINT>(wParam)) {
        case ABN_FULLSCREENAPP:
            fullscreenNotified_ = lParam != 0;
            log::Info(L"ABN_FULLSCREENAPP: {}", fullscreenNotified_);
            RecomputeSuppression();
            break;
        case ABN_STATECHANGE:
        case ABN_POSCHANGED:
            RefreshTaskbar(L"appbar notification");
            break;
        default:
            break;
        }
        Sync();
        return 0;

    case WM_DISPLAYCHANGE:
        RefreshTaskbar(L"WM_DISPLAYCHANGE");
        UpdateTray();
        Sync();
        return 0;

    case WM_WTSSESSION_CHANGE:
        switch (static_cast<UINT>(wParam)) {
        case WTS_SESSION_LOCK:
            locked_ = true;
            log::Info(L"Session locked");
            break;
        case WTS_SESSION_UNLOCK:
            locked_ = false;
            log::Info(L"Session unlocked");
            RefreshTaskbar(L"unlock");
            break;
        case WTS_CONSOLE_CONNECT:
            log::Info(L"Console session connected");
            RefreshTaskbar(L"session connect");
            break;
        case WTS_REMOTE_CONNECT:
            log::Info(L"Remote session connected");
            RefreshTaskbar(L"session connect");
            break;
        default:
            break;
        }
        RecomputeSuppression();
        Sync();
        return 0;

    case WM_POWERBROADCAST:
        switch (static_cast<UINT>(wParam)) {
        case PBT_POWERSETTINGCHANGE: {
            const auto* setting = reinterpret_cast<const POWERBROADCAST_SETTING*>(lParam);
            if (setting && setting->PowerSetting == kSessionDisplayStatus && setting->DataLength >= sizeof(DWORD)) {
                // 0 = off, 1 = on, 2 = dimmed by power management.
                const DWORD state = *reinterpret_cast<const DWORD*>(setting->Data);
                const bool off = state == 0;
                if (off != displayOff_) {
                    displayOff_ = off;
                    log::Info(L"Display {}", off ? L"off" : L"on");
                }
            }
            break;
        }
        case PBT_APMRESUMEAUTOMATIC:
        case PBT_APMRESUMESUSPEND:
            log::Info(L"Resumed from sleep");
            RefreshTaskbar(L"resume");
            for (TaskbarDimmingState& state : taskbarStates_) {
                state.machine.Poke();
            }
            if (pause_ == PauseMode::Timed) {
                const ULONGLONG now = UtcNowTicks();
                if (now >= pauseEndTicks_) {
                    Resume();
                } else {
                    SetTimer(hwnd_, kTimerPause, static_cast<UINT>((pauseEndTicks_ - now) / kTicksPerMs) + 1, nullptr);
                }
            }
            break;
        default:
            break;
        }
        RecomputeSuppression();
        Sync();
        return TRUE;

    case WM_SETTINGCHANGE:
        if (lParam != 0 && std::wstring_view(reinterpret_cast<const wchar_t*>(lParam)) == L"ImmersiveColorSet") {
            UpdateTray();
        }
        RefreshTaskbar(L"WM_SETTINGCHANGE");
        Sync();
        return 0;

    case WM_ENDSESSION:
        // Sign-out/shutdown, or an installer using Restart Manager (ENDSESSION_CLOSEAPP) asking us to exit.
        if (wParam) {
            log::Info(L"End of session requested (flags 0x{:X}); exiting", static_cast<UINT>(lParam));
            DestroyWindow(hwnd_);
        }
        return 0;

    case WM_DESTROY:
        Shutdown();
        PostQuitMessage(0);
        return 0;

    default:
        break;
    }
    return DefWindowProcW(hwnd_, message, wParam, lParam);
}

void AppHost::OnTimer(UINT_PTR id) {
    switch (id) {
    case kTimerPointer:
        KillTimer(hwnd_, kTimerPointer);
        pointerTimerArmed_ = false;
        UpdateHover();
        break;
    case kTimerAnimate:
        for (TaskbarDimmingState& state : taskbarStates_) {
            state.machine.Update();
        }
        break;
    case kTimerDeadline:
        KillTimer(hwnd_, kTimerDeadline);
        armedDeadline_.reset();
        UpdateHover();
        UpdateFullscreen();
        for (TaskbarDimmingState& state : taskbarStates_) {
            state.machine.Update();
        }
        break;
    case kTimerGuard:
        UpdateHover();
        UpdateFullscreen();
        RaiseOverlays();
        break;
    case kTimerPause:
        Resume();
        break;
    case kTimerPreview:
        KillTimer(hwnd_, kTimerPreview);
        previewLevel_.reset();
        break;
    case kTimerTrim:
        KillTimer(hwnd_, kTimerTrim);
        // Pages that are touched again (timer and hover paths) fault back in cheaply.
        SetProcessWorkingSetSizeEx(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1), 0);
        return;
    case kTimerSettings:
        KillTimer(hwnd_, kTimerSettings);
        if (settingsStore_.HasChanged()) {
            log::Info(L"Settings file changed; reloading");
            ReloadSettings(false);
        }
        break;
    default:
        return;
    }
    Sync();
}

void AppHost::RefreshTaskbar(const wchar_t* reason) {
    const bool changed = taskbar_.Refresh();
    const std::vector<TaskbarInfo>& taskbars = taskbar_.Taskbars();
    if (changed) {
        log::Info(L"Taskbars [{}]: count={} pid={} autoHide={}", reason, taskbars.size(), taskbar_.ProcessId(),
                  taskbar_.AutoHide());
        for (const TaskbarInfo& info : taskbars) {
            log::Info(L"  {} hwnd={} window={} visible={} monitor={} shown={}", info.primary ? L"primary" : L"secondary",
                      AsPointer(info.hwnd), ToString(info.windowRect), ToString(info.visibleRect),
                      ToString(info.monitorRect), info.visible);
        }
    }
    UpdateTaskbarStates();
    UpdateOverlays();
    std::vector<HWND> hwnds;
    hwnds.reserve(taskbars.size());
    for (const TaskbarInfo& info : taskbars) {
        hwnds.push_back(info.hwnd);
    }
    shell_.WatchTaskbars(std::move(hwnds), taskbar_.ProcessId());
    UpdateFullscreen();
    UpdateHover();
}

void AppHost::UpdateTaskbarStates() {
    std::vector<TaskbarDimmingState> states;
    const std::vector<TaskbarInfo>& taskbars = taskbar_.Taskbars();
    states.reserve(settings_.dimAllDisplays ? taskbars.size() : std::min<size_t>(1, taskbars.size()));
    for (const TaskbarInfo& info : taskbars) {
        if (!settings_.dimAllDisplays && !info.primary) {
            continue;
        }
        const auto existing = std::find_if(taskbarStates_.begin(), taskbarStates_.end(),
                                            [&info](const TaskbarDimmingState& state) {
                                                return state.taskbar == info.hwnd;
                                            });
        if (existing != taskbarStates_.end()) {
            states.push_back(std::move(*existing));
            states.back().monitor = info.monitor;
        } else {
            states.emplace_back(clock_, info.hwnd, info.monitor);
            states.back().machine.SetPolicy(ToPolicy(settings_));
        }
    }
    taskbarStates_ = std::move(states);
    RecomputeSuppression();
}

const TaskbarInfo* AppHost::FindTaskbar(HWND hwnd) const {
    const std::vector<TaskbarInfo>& taskbars = taskbar_.Taskbars();
    const auto found = std::find_if(taskbars.begin(), taskbars.end(),
                                    [hwnd](const TaskbarInfo& info) { return info.hwnd == hwnd; });
    return found == taskbars.end() ? nullptr : &*found;
}

void AppHost::UpdateOverlays() {
    const size_t wanted = std::max<size_t>(1, taskbarStates_.size());
    while (overlays_.size() < wanted) {
        OverlayWindow overlay;
        if (!overlay.Create(instance_)) {
            log::Info(L"Overlay creation failed: {}", GetLastError());
            break;
        }
        overlay.SetExcludeFromCapture(settings_.excludeFromCapture);
        overlays_.push_back(std::move(overlay));
    }
    if (overlays_.size() > wanted) {
        overlays_.resize(wanted);
    }
    for (size_t i = 0; i < overlays_.size() && i < taskbarStates_.size(); ++i) {
        if (const TaskbarInfo* taskbar = FindTaskbar(taskbarStates_[i].taskbar)) {
            overlays_[i].SetBounds(taskbar->visibleRect);
        }
    }
}

void AppHost::RaiseOverlays() {
    for (size_t i = 0; i < overlays_.size() && i < taskbarStates_.size(); ++i) {
        const TaskbarInfo* taskbar = FindTaskbar(taskbarStates_[i].taskbar);
        if (taskbar && overlays_[i].EnsureAbove(taskbar->hwnd)) {
            log::Info(L"Z-order: re-raised overlay above {} taskbar", taskbar->primary ? L"primary" : L"secondary");
        }
    }
}

bool AppHost::Dimmable(const TaskbarInfo& taskbar) const {
    return taskbar.visible &&
           !(settings_.hideInFullscreen && fullscreenMonitor_ != nullptr && taskbar.monitor == fullscreenMonitor_);
}

void AppHost::UpdateHover(bool buttonActivity) {
    if (taskbar_.AutoHide()) {
        pointerPosition_.reset();
        for (TaskbarDimmingState& state : taskbarStates_) {
            state.hover = false;
            state.pointerHeld = false;
            state.machine.SetHover(false);
            state.machine.SetPointerHeld(false);
            state.machine.SetInteraction(false);
        }
        return;
    }
    POINT cursor{};
    if (!GetCursorPos(&cursor)) {
        return;
    }
    const bool moved = pointerPosition_ &&
        (pointerPosition_->x != cursor.x || pointerPosition_->y != cursor.y);
    pointerPosition_ = cursor;
    const bool buttonDown = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0 ||
        (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0 ||
        (GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0 ||
        (GetAsyncKeyState(VK_XBUTTON1) & 0x8000) != 0 ||
        (GetAsyncKeyState(VK_XBUTTON2) & 0x8000) != 0;
    const HMONITOR cursorMonitor = MonitorFromPoint(cursor, MONITOR_DEFAULTTONULL);
    for (size_t i = 0; i < taskbarStates_.size(); ++i) {
        TaskbarDimmingState& state = taskbarStates_[i];
        const TaskbarInfo* taskbar = FindTaskbar(state.taskbar);
        const bool hover = taskbar && Dimmable(*taskbar) && PtInRect(&taskbar->visibleRect, cursor);
        const bool interaction = shellUiActive_ && settings_.wakeOnShellUi && state.monitor == cursorMonitor;
        state.pointerHeld = buttonDown && (hover || state.pointerHeld);
        if (hover != state.hover) {
            state.hover = hover;
            log::Debug(L"Hover {} taskbar: {} (raw input events so far: {})",
                       taskbar && taskbar->primary ? L"primary" : L"secondary", hover, rawInputEvents_);
            state.machine.SetHover(hover);
        }
        state.machine.SetPointerHeld(state.pointerHeld);
        state.machine.SetInteraction(interaction);
        if (hover && (moved || buttonActivity)) {
            state.machine.PointerActivity();
        }
    }
}

void AppHost::OnForeground(HWND foreground) {
    if (!foreground) {
        return;
    }
    const std::wstring windowClass = WindowClassName(foreground);
    const bool isTaskbar = windowClass == L"Shell_TrayWnd" || windowClass == L"Shell_SecondaryTrayWnd";
    const std::wstring image = isTaskbar ? std::wstring{} : ProcessImageName(foreground);
    const bool shellUi = !isTaskbar && IsShellUiProcess(image);
    log::Debug(L"Foreground: class={} image={} taskbar={} shellUi={}", windowClass, image, isTaskbar, shellUi);

    // Taskbar focus is a pulse, not a hold: explorer can keep focus long after the user moved away.
    if (isTaskbar && settings_.wakeOnTaskbarFocus) {
        const HMONITOR monitor = MonitorFromWindow(foreground, MONITOR_DEFAULTTONULL);
        for (TaskbarDimmingState& state : taskbarStates_) {
            if (state.monitor == monitor) {
                state.machine.Poke();
            }
        }
    }
    shellUiActive_ = shellUi;
    UpdateHover();
    UpdateFullscreen();
    RaiseOverlays();
}

void AppHost::UpdateFullscreen() {
    QUERY_USER_NOTIFICATION_STATE state{};
    const bool system = SUCCEEDED(SHQueryUserNotificationState(&state)) &&
        (state == QUNS_BUSY || state == QUNS_RUNNING_D3D_FULL_SCREEN || state == QUNS_PRESENTATION_MODE);
    const HMONITOR monitor = FullscreenMonitor();
    if (system != fullscreenSystem_ || monitor != fullscreenMonitor_) {
        fullscreenSystem_ = system;
        fullscreenMonitor_ = monitor;
        log::Info(L"Fullscreen: shell={} display={}", system, static_cast<void*>(monitor));
        RecomputeSuppression();
        UpdateHover();
        return;
    }
    RecomputeSuppression();
}

HMONITOR AppHost::FullscreenMonitor() const {
    const HWND foreground = GetForegroundWindow();
    if (!foreground || foreground == GetShellWindow() || foreground == GetDesktopWindow()) {
        return nullptr;
    }
    const std::wstring windowClass = WindowClassName(foreground);
    if (windowClass == L"Progman" || windowClass == L"WorkerW" || windowClass == L"Shell_TrayWnd" ||
        windowClass == L"Shell_SecondaryTrayWnd") {
        return nullptr;
    }
    const HMONITOR monitor = MonitorFromWindow(foreground, MONITOR_DEFAULTTONULL);
    MONITORINFO info{sizeof(info)};
    RECT rect{};
    if (!monitor || !GetMonitorInfoW(monitor, &info) || !GetWindowRect(foreground, &rect)) {
        return nullptr;
    }
    const RECT& bounds = info.rcMonitor;
    const bool covers = rect.left <= bounds.left && rect.top <= bounds.top && rect.right >= bounds.right &&
                        rect.bottom >= bounds.bottom;
    return covers ? monitor : nullptr;
}

void AppHost::RecomputeSuppression() {
    const bool found = !taskbarStates_.empty();
    const bool autoHide = found && taskbar_.AutoHide();
    const bool anyVisible = std::any_of(taskbarStates_.begin(), taskbarStates_.end(), [this](const auto& state) {
        const TaskbarInfo* taskbar = FindTaskbar(state.taskbar);
        return taskbar && taskbar->visible;
    });
    const bool allVisibleFullscreen = anyVisible &&
        std::none_of(taskbarStates_.begin(), taskbarStates_.end(), [this](const auto& state) {
            const TaskbarInfo* taskbar = FindTaskbar(state.taskbar);
            return taskbar && Dimmable(*taskbar);
        });

    std::wstring reasons;
    const auto add = [&reasons](bool active, const wchar_t* reason) {
        if (active) {
            reasons += reasons.empty() ? L"" : L", ";
            reasons += reason;
        }
    };
    add(pause_ != PauseMode::None, L"paused");
    add(!settings_.enabled, L"disabled in settings");
    add(!found, L"taskbar not found");
    add(autoHide, L"taskbar auto-hide");
    add(found && !autoHide && !anyVisible, L"taskbar hidden");
    add(settings_.hideInFullscreen &&
            (fullscreenNotified_ || fullscreenSystem_ || allVisibleFullscreen),
        L"fullscreen app");
    add(locked_, L"session locked");
    add(displayOff_, L"display off");

    if (reasons != suppressionReasons_) {
        log::Info(L"Suppression: {}", reasons.empty() ? L"none" : reasons);
        suppressionReasons_ = reasons;
    }
    const bool globallySuppressed =
        pause_ != PauseMode::None || !settings_.enabled || !found || autoHide ||
        (settings_.hideInFullscreen && (fullscreenNotified_ || fullscreenSystem_)) || locked_ || displayOff_;
    for (size_t i = 0; i < taskbarStates_.size(); ++i) {
        const TaskbarInfo* taskbar = FindTaskbar(taskbarStates_[i].taskbar);
        const bool taskbarHidden = !taskbar || !taskbar->visible;
        const bool fullscreen = taskbar && settings_.hideInFullscreen &&
                                fullscreenMonitor_ != nullptr && taskbar->monitor == fullscreenMonitor_;
        taskbarStates_[i].machine.SetSuppressed(globallySuppressed || taskbarHidden || fullscreen);
    }
}

void AppHost::Sync() {
    if (shutDown_) {
        return;
    }
    for (size_t i = 0; i < overlays_.size(); ++i) {
        double opacity = 0.0;
        if (i < taskbarStates_.size()) {
            const TaskbarInfo* taskbar = FindTaskbar(taskbarStates_[i].taskbar);
            if (taskbar && previewLevel_ && Dimmable(*taskbar) &&
                taskbarStates_[i].machine.State() != DimState::Suppressed) {
                opacity = *previewLevel_;
            } else if (taskbar && Dimmable(*taskbar)) {
                opacity = taskbarStates_[i].machine.Opacity();
            }
        }
        overlays_[i].SetOpacity(opacity);
    }

    const bool animating = std::any_of(taskbarStates_.begin(), taskbarStates_.end(),
                                       [](const TaskbarDimmingState& state) { return state.machine.IsAnimating(); });
    if (animating != animationTimerArmed_) {
        if (animating) {
            SetTimer(hwnd_, kTimerAnimate, kAnimationFrameMs, nullptr);
        } else {
            KillTimer(hwnd_, kTimerAnimate);
        }
        animationTimerArmed_ = animating;
    }

    std::optional<TimePoint> deadline;
    for (const TaskbarDimmingState& state : taskbarStates_) {
        const std::optional<TimePoint> next = state.machine.NextDeadline();
        if (next && (!deadline || *next < *deadline)) {
            deadline = next;
        }
    }
    if (deadline != armedDeadline_) {
        KillTimer(hwnd_, kTimerDeadline);
        if (deadline) {
            const long long remaining =
                std::chrono::duration_cast<std::chrono::milliseconds>(*deadline - clock_.Now()).count();
            const auto delay =
                static_cast<UINT>(std::clamp<long long>(remaining + 1, USER_TIMER_MINIMUM, 24LL * 60 * 60 * 1000));
            SetTimer(hwnd_, kTimerDeadline, delay, nullptr);
        }
        armedDeadline_ = deadline;
    }

    // Nothing to watch while locked, with the display off (GetCursorPos also fails on the secure desktop), or
    // while the taskbar auto-hides (OLEDbar is paused until the setting changes).
    UINT guardInterval = 0;
    if (!locked_ && !displayOff_ && !taskbar_.AutoHide()) {
        const bool shown =
            std::any_of(overlays_.begin(), overlays_.end(), [](const OverlayWindow& o) { return o.IsShown(); });
        const bool hover = std::any_of(taskbarStates_.begin(), taskbarStates_.end(),
                                       [](const TaskbarDimmingState& state) {
                                           return state.hover || state.pointerHeld;
                                       });
        if (hover) {
            guardInterval = kGuardHoverMs;
        } else if (shown || !rawInputActive_) {
            guardInterval = kGuardDimmedMs;
        }
    }
    if (guardInterval != guardIntervalMs_) {
        if (guardInterval != 0) {
            SetTimer(hwnd_, kTimerGuard, guardInterval, nullptr);
        } else {
            KillTimer(hwnd_, kTimerGuard);
        }
        guardIntervalMs_ = guardInterval;
    }

    for (size_t i = 0; i < taskbarStates_.size(); ++i) {
        TaskbarDimmingState& state = taskbarStates_[i];
        if (state.machine.State() != state.loggedState) {
            const TaskbarInfo* taskbar = FindTaskbar(state.taskbar);
            log::Info(L"State {} taskbar {} -> {} (opacity {:.2f})",
                      taskbar && taskbar->primary ? L"primary" : L"secondary",
                      ToString(state.loggedState), ToString(state.machine.State()), state.machine.Opacity());
            state.loggedState = state.machine.State();
        }
    }
}

void AppHost::ShowTrayMenu(POINT anchor) {
    unique_menu menu(CreatePopupMenu());
    if (!menu) {
        return;
    }
    AppendMenuW(menu.get(), MF_STRING | MF_GRAYED, 0, L"OLEDbar " OLEDBAR_VERSION_WSTRING);
    AppendMenuW(menu.get(), MF_SEPARATOR, 0, nullptr);
    if (pause_ != PauseMode::None || !settings_.enabled) {
        AppendMenuW(menu.get(), MF_STRING, kCmdResume, L"Resume");
    } else {
        // Owned by `menu` once appended; destroyed with it.
        HMENU pauseMenu = CreatePopupMenu();
        AppendMenuW(pauseMenu, MF_STRING, kCmdPause15, L"For 15 minutes");
        AppendMenuW(pauseMenu, MF_STRING, kCmdPause60, L"For 1 hour");
        AppendMenuW(pauseMenu, MF_STRING, kCmdPauseUntilResumed, L"Until I resume");
        AppendMenuW(menu.get(), MF_POPUP, reinterpret_cast<UINT_PTR>(pauseMenu), L"Pause");
    }
    const bool canDim = std::any_of(taskbarStates_.begin(), taskbarStates_.end(),
                                    [](const TaskbarDimmingState& state) {
                                        return state.machine.State() != DimState::Suppressed;
                                    });
    AppendMenuW(menu.get(), MF_STRING | (canDim ? MF_ENABLED : MF_GRAYED), kCmdDimNow, L"Dim now");
    AppendMenuW(menu.get(), MF_SEPARATOR, 0, nullptr);
    // The shortcut is shown right-aligned after the tab.
    std::wstring toggleText = L"Toggle &desktop icons";
    if (registeredHotkey_.IsSet()) {
        toggleText += L"\t" + Widen(FormatHotkey(registeredHotkey_));
    }
    AppendMenuW(menu.get(), MF_STRING, kCmdToggleDesktopIcons, toggleText.c_str());
    AppendMenuW(menu.get(), MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu.get(), MF_STRING, kCmdSettings, L"&Settings...");
    SetMenuDefaultItem(menu.get(), kCmdSettings, FALSE);
    AppendMenuW(menu.get(), MF_STRING, kCmdOpenLog, L"Open log");
    AppendMenuW(menu.get(), MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu.get(), MF_STRING, kCmdAbout, L"&About OLEDbar...");
    AppendMenuW(menu.get(), MF_STRING, kCmdExit, L"Exit");

    // Required so the menu closes when the user clicks elsewhere.
    SetForegroundWindow(hwnd_);
    const auto command = static_cast<UINT>(TrackPopupMenuEx(
        menu.get(), TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, anchor.x, anchor.y, hwnd_,
        nullptr));
    PostMessageW(hwnd_, WM_NULL, 0, 0);

    switch (command) {
    case kCmdPause15:
        Pause(PauseMode::Timed, 15);
        break;
    case kCmdPause60:
        Pause(PauseMode::Timed, 60);
        break;
    case kCmdPauseUntilResumed:
        Pause(PauseMode::UntilResumed, 0);
        break;
    case kCmdResume:
        Resume();
        if (!settings_.enabled) {
            TurnDimmingOn();
        }
        break;
    case kCmdDimNow:
        UpdateFullscreen();
        for (TaskbarDimmingState& state : taskbarStates_) {
            state.machine.DimNow();
        }
        break;
    case kCmdToggleDesktopIcons:
        OnToggleDesktopIcons(L"tray menu");
        break;
    case kCmdSettings:
        ShowSettings();
        break;
    case kCmdOpenLog:
        OpenFile(log::Path());
        break;
    case kCmdAbout:
        ShowAbout();
        break;
    case kCmdExit:
        DestroyWindow(hwnd_);
        return;
    default:
        break;
    }
    Sync();
}

}  // namespace dimmer
