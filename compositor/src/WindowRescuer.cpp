#include "WindowRescuer.h"
#include "MonitorUtil.h"
#include "Geometry.h"
#include "Log.h"

#include <dwmapi.h>
#include <algorithm>

namespace ds {

namespace {

// Only one rescuer exists; WinEvent callbacks carry no user data.
WindowRescuer* g_instance = nullptr;

constexpr DWORD kDebounceMs    = 300;   // LOCATIONCHANGE quiet period
constexpr DWORD kRescueEveryMs = 5000;  // per-hwnd rate limit
constexpr DWORD kRectsMaxAgeMs = 1000;  // lazy re-resolve of display geometry
constexpr LONG  kMinRescueW = 100;      // ignore tiny transient popups
constexpr LONG  kMinRescueH = 50;
constexpr DWORD kInitialSweepDelayMs = 500;    // let the display topology settle
constexpr DWORD kDisplayChangeSweepDelayMs = 1000;
constexpr UINT  kMsgScheduleSweep = WM_APP + 1;  // posted by OnDisplayChange
// Launch-follow only applies to a window shown within this long of its
// creation; later first-shows (tray apps opening a settings window hours
// later) are not "launches" and keep their normal placement.
constexpr DWORD kLaunchWindowMs = 10000;
constexpr size_t kMaxTrackedNewWindows = 256;
constexpr DWORD kLaunchGuardMs = 6000;          // watch a moved window this long
constexpr int   kMaxLaunchCorrections = 3;       // then let the app have its way

bool RectContainsPoint(const RECT& r, POINT p) {
    return p.x >= r.left && p.x < r.right && p.y >= r.top && p.y < r.bottom;
}

BOOL CALLBACK CollectTopLevel(HWND hwnd, LPARAM lp) {
    reinterpret_cast<std::vector<HWND>*>(lp)->push_back(hwnd);
    return TRUE;
}

// Shell surfaces, menus, tooltips and flyouts: never relocate these.
const wchar_t* const kExcludedClasses[] = {
    L"Progman",
    L"WorkerW",
    L"Shell_TrayWnd",
    L"Shell_SecondaryTrayWnd",
    L"NotifyIconOverflowWindow",
    L"TopLevelWindowForOverflowXamlIsland",
    L"Windows.UI.Core.CoreWindow",
    L"Xaml_WindowedPopupClass",
    L"XamlExplorerHostIslandWindow",
    L"Windows.UI.Composition.DesktopWindowContentBridge",
    L"ForegroundStaging",
    L"MultitaskingViewFrame",
    L"TaskListThumbnailWnd",
    L"DV2ControlHost",
    L"SysShadow",
    L"#32768",              // menus
    L"tooltips_class32",
    L"DeskSplitCompositorWindow",
};

// Hosts whose windows are flyouts / logon UI rather than app windows.
const wchar_t* const kExcludedProcesses[] = {
    L"winlogon.exe",
    L"logonui.exe",
    L"shellexperiencehost.exe",
    L"startmenuexperiencehost.exe",
    L"searchhost.exe",
    L"textinputhost.exe",
};

bool IsExcludedClass(HWND hwnd) {
    wchar_t cls[128] = {};
    if (::GetClassNameW(hwnd, cls, _countof(cls)) == 0) return true;
    for (const wchar_t* name : kExcludedClasses) {
        if (::_wcsicmp(cls, name) == 0) return true;
    }
    return false;
}

bool IsExcludedProcess(HWND hwnd, DWORD ownPid) {
    DWORD pid = 0;
    ::GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || pid == ownPid) return true;

    HANDLE proc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) return true;   // protected / inaccessible: leave it alone

    wchar_t path[MAX_PATH] = {};
    DWORD   len = _countof(path);
    const BOOL ok = ::QueryFullProcessImageNameW(proc, 0, path, &len);
    ::CloseHandle(proc);
    if (!ok) return true;

    const wchar_t* base = ::wcsrchr(path, L'\\');
    base = base ? base + 1 : path;
    for (const wchar_t* name : kExcludedProcesses) {
        if (::_wcsicmp(base, name) == 0) return true;
    }
    return false;
}

bool IsCloaked(HWND hwnd) {
    DWORD cloaked = 0;
    const HRESULT hr = ::DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked,
                                               sizeof(cloaked));
    return SUCCEEDED(hr) && cloaked != 0;
}

} // namespace

WindowRescuer::~WindowRescuer() {
    Stop();
}

bool WindowRescuer::Start(const std::wstring& coveredDevice,
                          const std::vector<std::wstring>& segmentDevices,
                          bool followLaunch) {
    if (m_thread.joinable()) return true;
    if (segmentDevices.empty()) return false;

    m_coveredDevice = coveredDevice;
    m_segmentDevices = segmentDevices;
    m_targetDevice = segmentDevices[0];
    m_followLaunch = followLaunch;
    m_ownPid = ::GetCurrentProcessId();
    m_ready = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_instance = this;

    m_thread = std::thread([this] { ThreadMain(); });

    if (m_ready) ::WaitForSingleObject(m_ready, 5000);
    return true;
}

void WindowRescuer::Stop() {
    const DWORD tid = m_threadId.load(std::memory_order_acquire);
    if (tid != 0) ::PostThreadMessageW(tid, WM_QUIT, 0, 0);
    if (m_thread.joinable()) m_thread.join();
    m_threadId.store(0, std::memory_order_release);
    if (m_ready) {
        ::CloseHandle(m_ready);
        m_ready = nullptr;
    }
    if (g_instance == this) g_instance = nullptr;
}

void WindowRescuer::OnDisplayChange() {
    m_rectsDirty.store(true, std::memory_order_release);
    // Windows relocates windows itself when the topology changes (e.g. when a
    // split is applied), so re-check everything once things have settled.
    const DWORD tid = m_threadId.load(std::memory_order_acquire);
    if (tid != 0) ::PostThreadMessageW(tid, kMsgScheduleSweep, 0, 0);
}

void CALLBACK WindowRescuer::EventProc(HWINEVENTHOOK, DWORD event, HWND hwnd,
                                       LONG idObject, LONG idChild, DWORD, DWORD) {
    if (g_instance) g_instance->HandleEvent(event, hwnd, idObject, idChild);
}

void WindowRescuer::ThreadMain() {
    ::SetThreadDescription(::GetCurrentThread(), L"dscomp-rescuer");
    m_threadId.store(::GetCurrentThreadId(), std::memory_order_release);

    // Force a message queue to exist before anyone can PostThreadMessage to us.
    MSG probe = {};
    ::PeekMessageW(&probe, nullptr, WM_USER, WM_USER, PM_NOREMOVE);

    const DWORD flags = WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS;
    m_hookShow = ::SetWinEventHook(EVENT_OBJECT_SHOW, EVENT_OBJECT_SHOW, nullptr,
                                   EventProc, 0, 0, flags);
    // START cancels a launch-follow guard (the user is moving the window
    // themselves); END is a rescue trigger. The two ids are adjacent.
    m_hookMoveSizeEnd = ::SetWinEventHook(EVENT_SYSTEM_MOVESIZESTART,
                                          EVENT_SYSTEM_MOVESIZEEND, nullptr,
                                          EventProc, 0, 0, flags);
    m_hookLocation = ::SetWinEventHook(EVENT_OBJECT_LOCATIONCHANGE,
                                       EVENT_OBJECT_LOCATIONCHANGE, nullptr,
                                       EventProc, 0, 0, flags);
    // Activating a window that never moves (e.g. clicking its taskbar button)
    // fires none of the events above, but does change the foreground window.
    m_hookForeground = ::SetWinEventHook(EVENT_SYSTEM_FOREGROUND,
                                         EVENT_SYSTEM_FOREGROUND, nullptr,
                                         EventProc, 0, 0, flags);

    if (m_followLaunch) {
        m_hookCreate = ::SetWinEventHook(EVENT_OBJECT_CREATE, EVENT_OBJECT_CREATE,
                                         nullptr, EventProc, 0, 0, flags);
        m_hookUncloaked = ::SetWinEventHook(EVENT_OBJECT_UNCLOAKED,
                                            EVENT_OBJECT_UNCLOAKED, nullptr,
                                            EventProc, 0, 0, flags);
        if (!m_hookCreate) {
            DS_WARN(L"SetWinEventHook(CREATE) failed: %s - launch-follow inactive",
                    HrString(HRESULT_FROM_WIN32(::GetLastError())));
        }
    }

    const bool ok = m_hookShow || m_hookMoveSizeEnd || m_hookLocation ||
                    m_hookForeground;
    if (ok) {
        DS_LOG(L"window rescuer watching '%s', relocating to '%s'",
               m_coveredDevice.c_str(), m_targetDevice.c_str());
        if (m_hookCreate && m_hookShow) {
            DS_LOG(L"launch-follow active: new windows open on the segment the "
                   L"cursor is on");
        }
    } else {
        DS_WARN(L"SetWinEventHook failed: %s - window rescuer inactive",
                HrString(HRESULT_FROM_WIN32(::GetLastError())));
    }
    if (m_ready) ::SetEvent(m_ready);

    if (ok) {
        ScheduleSweep(kInitialSweepDelayMs);

        MSG msg = {};
        while (::GetMessageW(&msg, nullptr, 0, 0) > 0) {
            if (msg.message == WM_TIMER && m_debounceTimer != 0 &&
                msg.wParam == m_debounceTimer) {
                FlushPending();
                continue;
            }
            if (msg.message == WM_TIMER && m_sweepTimer != 0 &&
                msg.wParam == m_sweepTimer) {
                ::KillTimer(nullptr, m_sweepTimer);
                m_sweepTimer = 0;
                SweepExisting();
                continue;
            }
            if (msg.message == kMsgScheduleSweep) {
                ScheduleSweep(kDisplayChangeSweepDelayMs);
                continue;
            }
            ::TranslateMessage(&msg);
            ::DispatchMessageW(&msg);
        }
    }

    if (m_debounceTimer) {
        ::KillTimer(nullptr, m_debounceTimer);
        m_debounceTimer = 0;
    }
    if (m_sweepTimer) {
        ::KillTimer(nullptr, m_sweepTimer);
        m_sweepTimer = 0;
    }
    if (m_hookShow)        { ::UnhookWinEvent(m_hookShow);        m_hookShow = nullptr; }
    if (m_hookMoveSizeEnd) { ::UnhookWinEvent(m_hookMoveSizeEnd); m_hookMoveSizeEnd = nullptr; }
    if (m_hookLocation)    { ::UnhookWinEvent(m_hookLocation);    m_hookLocation = nullptr; }
    if (m_hookForeground)  { ::UnhookWinEvent(m_hookForeground);  m_hookForeground = nullptr; }
    if (m_hookCreate)      { ::UnhookWinEvent(m_hookCreate);      m_hookCreate = nullptr; }
    if (m_hookUncloaked)   { ::UnhookWinEvent(m_hookUncloaked);   m_hookUncloaked = nullptr; }
    m_newWindows.clear();
    m_launchGuards.clear();
    m_pending.clear();
    m_lastRescue.clear();
    DS_VERB(L"window rescuer thread exiting");
}

void WindowRescuer::HandleEvent(DWORD event, HWND hwnd, LONG idObject, LONG idChild) {
    // Only whole top-level windows; ignoring caret/cursor/child accessibility
    // objects is what makes watching LOCATIONCHANGE affordable at all.
    if (hwnd == nullptr || idObject != OBJID_WINDOW || idChild != CHILDID_SELF) return;

    if (event == EVENT_OBJECT_LOCATIONCHANGE) {
        // Debounce: coalesce the storm a drag or animation produces and act
        // once things settle. SetTimer with the same id restarts the interval.
        if (std::find(m_pending.begin(), m_pending.end(), hwnd) == m_pending.end()) {
            if (m_pending.size() < 64) m_pending.push_back(hwnd);
        }
        // Feeding the previous id back in resets that timer; passing 0 (or an
        // id that no longer exists) makes the system allocate a fresh one.
        m_debounceTimer = ::SetTimer(nullptr, m_debounceTimer, kDebounceMs, nullptr);
        return;
    }
    if (event == EVENT_OBJECT_CREATE) {
        RecordCreated(hwnd);
        return;
    }
    if (event == EVENT_SYSTEM_MOVESIZESTART) {
        m_launchGuards.erase(hwnd);   // a manual move always wins
        return;
    }
    if (event == EVENT_OBJECT_UNCLOAKED) {
        PlaceNewWindow(hwnd);
        return;
    }
    if (event == EVENT_OBJECT_SHOW && PlaceNewWindow(hwnd)) return;
    Evaluate(hwnd);
}

void WindowRescuer::RecordCreated(HWND hwnd) {
    // CREATE fires for every window in the system, children included; only
    // top-level windows can be placed, so drop the rest straight away.
    if (::GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_CHILD) return;

    const DWORD now = ::GetTickCount();
    if (m_newWindows.size() >= kMaxTrackedNewWindows) {
        for (auto i = m_newWindows.begin(); i != m_newWindows.end();) {
            i = ((now - i->second.createdTick) > kLaunchWindowMs) ? m_newWindows.erase(i)
                                                                  : std::next(i);
        }
        if (m_newWindows.size() >= kMaxTrackedNewWindows) return;
    }

    NewWindow nw = {};
    nw.createdTick = now;
    if (!::GetCursorPos(&nw.cursor)) return;
    m_newWindows[hwnd] = nw;
}

bool WindowRescuer::PlaceNewWindow(HWND hwnd) {
    if (!m_followLaunch) return false;

    auto it = m_newWindows.find(hwnd);
    if (it == m_newWindows.end()) return false;
    const NewWindow nw = it->second;
    if ((::GetTickCount() - nw.createdTick) > kLaunchWindowMs) {
        m_newWindows.erase(it);
        return false;
    }
    // UWP / packaged apps show their frame cloaked and uncloak it once ready;
    // wait for EVENT_OBJECT_UNCLOAKED rather than giving up on them.
    if (IsCloaked(hwnd)) return false;
    // One shot per window: only its first real appearance is a launch.
    m_newWindows.erase(it);
    if (!RefreshRects()) return false;

    // Which segment was the user on when this window was created?
    size_t target = m_segmentRects.size();
    for (size_t i = 0; i < m_segmentRects.size(); ++i) {
        if (!RectIsEmpty(m_segmentRects[i]) && RectContainsPoint(m_segmentRects[i], nw.cursor)) {
            target = i;
            break;
        }
    }
    if (target == m_segmentRects.size()) return false;   // cursor not on a segment

    RECT wr = {};
    if (!IsMovableAppWindow(hwnd, wr)) return false;
    // Dialogs and other owned windows belong next to their owner.
    if (::GetWindow(hwnd, GW_OWNER) != nullptr) return false;

    // Guard it even when it already opened on the right segment: apps that
    // restore a saved position do so right after this first show.
    LaunchGuard guard = {};
    guard.target = target;
    guard.sinceTick = ::GetTickCount();
    guard.corrections = 0;
    if (m_launchGuards.size() > 64) {
        for (auto i = m_launchGuards.begin(); i != m_launchGuards.end();) {
            i = ((guard.sinceTick - i->second.sinceTick) > kLaunchGuardMs)
                    ? m_launchGuards.erase(i) : std::next(i);
        }
    }
    m_launchGuards[hwnd] = guard;

    if (!MoveToSegment(hwnd, target, wr)) return false;   // already there
    DS_VERB(L"launch-follow: moved new window to segment %zu ('%s')", target + 1,
            m_segmentDevices[target].c_str());
    return true;
}

bool WindowRescuer::MoveToSegment(HWND hwnd, size_t target, RECT wr) {
    if (target >= m_segmentRects.size() || RectIsEmpty(m_segmentRects[target])) return false;

    const RECT& seg = m_segmentRects[target];
    POINT centre = { seg.left + (seg.right - seg.left) / 2, seg.top + (seg.bottom - seg.top) / 2 };
    HMONITOR targetMon = ::MonitorFromPoint(centre, MONITOR_DEFAULTTONULL);
    HMONITOR windowMon = ::MonitorFromRect(&wr, MONITOR_DEFAULTTONEAREST);
    if (!targetMon || targetMon == windowMon) return false;   // already there

    MONITORINFO fromInfo = { sizeof(fromInfo) };
    MONITORINFO toInfo = { sizeof(toInfo) };
    if (!::GetMonitorInfoW(windowMon, &fromInfo) || !::GetMonitorInfoW(targetMon, &toInfo)) {
        return false;
    }

    const bool maximized = ::IsZoomed(hwnd) != FALSE;
    if (maximized) {
        ::ShowWindow(hwnd, SW_RESTORE);
        if (!::GetWindowRect(hwnd, &wr)) return false;
        // The restored rect may sit on yet another monitor; measure from there.
        HMONITOR restoredMon = ::MonitorFromRect(&wr, MONITOR_DEFAULTTONEAREST);
        if (restoredMon) ::GetMonitorInfoW(restoredMon, &fromInfo);
    }

    // A window that opened behind the compositor has no meaningful offset to
    // keep; centre it like a rescue. Otherwise keep its spot, on the new screen.
    const RECT place = IsMostlyInside(wr, m_coveredRect)
        ? ComputeRescuePlacement(toInfo.rcWork, wr)
        : ComputeTransferPlacement(fromInfo.rcWork, toInfo.rcWork, wr);
    MoveWindowTo(hwnd, place, maximized);

    // This was a deliberate move: keep the rescuer from reacting to it.
    m_lastRescue[hwnd] = ::GetTickCount();
    return true;
}

bool WindowRescuer::EnforceLaunchTarget(HWND hwnd) {
    auto it = m_launchGuards.find(hwnd);
    if (it == m_launchGuards.end()) return false;

    LaunchGuard& g = it->second;
    if ((::GetTickCount() - g.sinceTick) > kLaunchGuardMs ||
        g.corrections >= kMaxLaunchCorrections || !::IsWindow(hwnd)) {
        m_launchGuards.erase(it);
        return false;
    }
    if (!RefreshRects()) return true;

    RECT wr = {};
    if (!::IsWindowVisible(hwnd) || ::IsIconic(hwnd) || !::GetWindowRect(hwnd, &wr)) return true;
    if (!MoveToSegment(hwnd, g.target, wr)) return true;   // still on its segment

    ++g.corrections;
    DS_VERB(L"launch-follow: window moved itself off segment %zu; moved it back (%d/%d)",
            g.target + 1, g.corrections, kMaxLaunchCorrections);
    return true;
}

void WindowRescuer::MoveWindowTo(HWND hwnd, const RECT& place, bool maximized) {
    const int x = place.left;
    const int y = place.top;
    const int w = place.right - place.left;
    const int h = place.bottom - place.top;
    if (!::SetWindowPos(hwnd, nullptr, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE)) {
        DS_VERB(L"moving window failed: %s",
                HrString(HRESULT_FROM_WIN32(::GetLastError())));
        return;
    }
    if (maximized) ::ShowWindow(hwnd, SW_MAXIMIZE);
}

void WindowRescuer::FlushPending() {
    if (m_debounceTimer) {
        ::KillTimer(nullptr, m_debounceTimer);
        m_debounceTimer = 0;
    }
    std::vector<HWND> batch;
    batch.swap(m_pending);
    for (HWND h : batch) {
        if (EnforceLaunchTarget(h)) continue;
        Evaluate(h);
    }
}

void WindowRescuer::ScheduleSweep(DWORD delayMs) {
    // Same pattern as the debounce timer: feeding the id back resets it.
    m_sweepTimer = ::SetTimer(nullptr, m_sweepTimer, delayMs, nullptr);
}

void WindowRescuer::SweepExisting() {
    // Collect first, evaluate after: Evaluate makes cross-process calls that
    // should not run inside the EnumWindows callback.
    std::vector<HWND> all;
    ::EnumWindows(CollectTopLevel, reinterpret_cast<LPARAM>(&all));
    DS_VERB(L"window rescuer sweeping %zu existing top-level windows", all.size());
    for (HWND h : all) {
        if (::IsIconic(h)) RescueMinimized(h);
        else               Evaluate(h);
    }
}

// A minimized window sits at (-32000,-32000), so the normal rescue never sees
// it; it would only be caught once restored, after appearing behind the
// compositor. Move its RESTORE position onto segment 1 instead, leaving it
// minimized, so it comes back (and Peek previews it) on a visible screen.
void WindowRescuer::RescueMinimized(HWND hwnd) {
    if (!RefreshRects()) return;
    if (!::IsWindowVisible(hwnd)) return;   // hidden + minimized: not on the taskbar

    const LONG_PTR style = ::GetWindowLongPtrW(hwnd, GWL_STYLE);
    const LONG_PTR ex = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((style & WS_CHILD) || (ex & WS_EX_TOOLWINDOW) || (ex & WS_EX_NOACTIVATE)) return;

    WINDOWPLACEMENT wp = { sizeof(wp) };
    if (!::GetWindowPlacement(hwnd, &wp)) return;

    // rcNormalPosition is in WORKSPACE coordinates: relative to the primary
    // monitor's work area, not to the virtual-desktop origin.
    POINT origin = { 0, 0 };
    MONITORINFO primary = { sizeof(primary) };
    if (!::GetMonitorInfoW(::MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY), &primary)) return;
    const LONG offX = primary.rcWork.left;
    const LONG offY = primary.rcWork.top;

    RECT normal = wp.rcNormalPosition;
    ::OffsetRect(&normal, offX, offY);
    if (RectIsEmpty(normal) || !IsMostlyInside(normal, m_coveredRect)) return;

    if (::GetAncestor(hwnd, GA_ROOT) != hwnd) return;
    if (IsExcludedClass(hwnd) || IsExcludedProcess(hwnd, m_ownPid)) return;
    if (!RateLimit(hwnd)) return;

    RECT place = ComputeRescuePlacement(m_targetWork, normal);
    ::OffsetRect(&place, -offX, -offY);
    wp.rcNormalPosition = place;
    wp.showCmd = SW_SHOWMINNOACTIVE;   // stay minimized, don't steal focus
    wp.flags &= WPF_RESTORETOMAXIMIZED; // keep "restore to maximized"; drop the rest

    if (!::SetWindowPlacement(hwnd, &wp)) {
        DS_VERB(L"moving restore position of a minimized window failed: %s",
                HrString(HRESULT_FROM_WIN32(::GetLastError())));
        return;
    }
    DS_VERB(L"moved restore position of minimized window onto segment 1");
}

bool WindowRescuer::RefreshRects() {
    const DWORD now = ::GetTickCount();
    if (m_rectsDirty.exchange(false, std::memory_order_acq_rel)) {
        m_rectsValid = false;
    } else if (m_rectsValid && (now - m_rectsTick) < kRectsMaxAgeMs) {
        return true;
    }

    std::vector<MonitorEntry> all;
    EnumerateMonitors(all);

    m_segmentRects.assign(m_segmentDevices.size(), RECT{});
    for (const MonitorEntry& e : all) {
        for (size_t i = 0; i < m_segmentDevices.size(); ++i) {
            if (::_wcsicmp(e.device.c_str(), m_segmentDevices[i].c_str()) == 0) {
                m_segmentRects[i] = e.rect;
            }
        }
    }

    bool haveCovered = false;
    bool haveTarget = false;
    for (const MonitorEntry& e : all) {
        if (::_wcsicmp(e.device.c_str(), m_coveredDevice.c_str()) == 0) {
            m_coveredRect = e.rect;
            haveCovered = true;
        }
        if (::_wcsicmp(e.device.c_str(), m_targetDevice.c_str()) == 0) {
            m_targetWork = e.work;
            haveTarget = true;
        }
    }
    m_rectsValid = haveCovered && haveTarget && !RectIsEmpty(m_coveredRect) &&
                   !RectIsEmpty(m_targetWork);
    m_rectsTick = now;
    return m_rectsValid;
}

bool WindowRescuer::RateLimit(HWND hwnd) {
    const DWORD now = ::GetTickCount();
    auto it = m_lastRescue.find(hwnd);
    if (it != m_lastRescue.end() && (now - it->second) < kRescueEveryMs) {
        return false;   // too soon; don't fight an app that repositions itself
    }
    if (m_lastRescue.size() > 256) {
        for (auto i = m_lastRescue.begin(); i != m_lastRescue.end();) {
            i = ((now - i->second) > (kRescueEveryMs * 4)) ? m_lastRescue.erase(i)
                                                           : std::next(i);
        }
    }
    m_lastRescue[hwnd] = now;
    return true;
}

// Ordered cheapest-first: EVENT_OBJECT_SHOW fires for every window on the
// system, and almost none of them are on the covered monitor, so the geometry
// test runs before the class lookup and long before OpenProcess.
bool WindowRescuer::ShouldRescue(HWND hwnd, RECT& windowRect) const {
    // Cheap geometry rejection first; IsMovableAppWindow does the rest.
    if (!::IsWindow(hwnd) || !::GetWindowRect(hwnd, &windowRect)) return false;
    if (!IsMostlyInside(windowRect, m_coveredRect)) return false;
    return IsMovableAppWindow(hwnd, windowRect);
}

// A real, visible, top-level app window of a reasonable size - not a shell
// surface, menu, tooltip, flyout or one of our own windows.
bool WindowRescuer::IsMovableAppWindow(HWND hwnd, RECT& windowRect) const {
    if (!::IsWindow(hwnd) || !::IsWindowVisible(hwnd)) return false;

    const LONG_PTR style = ::GetWindowLongPtrW(hwnd, GWL_STYLE);
    const LONG_PTR ex = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (style & WS_CHILD) return false;
    if (ex & WS_EX_TOOLWINDOW) return false;
    if (ex & WS_EX_NOACTIVATE) return false;

    if (!::GetWindowRect(hwnd, &windowRect)) return false;
    if (RectIsEmpty(windowRect)) return false;
    if ((windowRect.right - windowRect.left) < kMinRescueW ||
        (windowRect.bottom - windowRect.top) < kMinRescueH) {
        return false;
    }

    if (::GetAncestor(hwnd, GA_ROOT) != hwnd) return false;      // top-level only
    if (IsExcludedClass(hwnd)) return false;
    if (IsCloaked(hwnd)) return false;
    if (IsExcludedProcess(hwnd, m_ownPid)) return false;
    return true;
}

void WindowRescuer::Evaluate(HWND hwnd) {
    if (!RefreshRects()) return;

    RECT wr = {};
    if (!ShouldRescue(hwnd, wr)) return;
    if (!RateLimit(hwnd)) return;

    wchar_t title[128] = {};
    ::GetWindowTextW(hwnd, title, _countof(title));
    wchar_t cls[64] = {};
    ::GetClassNameW(hwnd, cls, _countof(cls));
    const RECT before = wr;

    const bool maximized = ::IsZoomed(hwnd) != FALSE;
    if (maximized) {
        // A maximized window cannot be moved; restore it, place the restored
        // rect on the target monitor, then maximize again - it maximizes onto
        // whichever monitor it now sits on.
        ::ShowWindow(hwnd, SW_RESTORE);
        if (!::GetWindowRect(hwnd, &wr)) return;
    }

    const RECT place = ComputeRescuePlacement(m_targetWork, wr);
    const int x = place.left;
    const int y = place.top;
    const int w = place.right - place.left;
    const int h = place.bottom - place.top;

    if (!::SetWindowPos(hwnd, nullptr, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE)) {
        DS_VERB(L"rescue of '%s' [%s] failed: %s", title, cls,
                HrString(HRESULT_FROM_WIN32(::GetLastError())));
        return;
    }
    if (maximized) ::ShowWindow(hwnd, SW_MAXIMIZE);

    DS_VERB(L"rescued '%s' [%s] from (%ld,%ld)-(%ld,%ld) to (%d,%d) %dx%d%s", title,
            cls, before.left, before.top, before.right, before.bottom, x, y, w, h,
            maximized ? L" (re-maximized)" : L"");
}

} // namespace ds
