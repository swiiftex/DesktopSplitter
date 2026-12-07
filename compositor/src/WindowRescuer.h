// WindowRescuer.h - relocates app windows that open behind the compositor.
//
// The compositor covers the physical monitor, so any window that opens or is
// restored inside that region is simply invisible. This watcher spots them and
// moves them onto the first configured virtual monitor.
//
// It runs on its own thread with its own message pump. That matters: relocating
// another process's window is a cross-process SetWindowPos which can block on a
// hung app, and the UI thread also services the WH_MOUSE_LL confinement hook -
// stalling it would stall system-wide mouse input.
#pragma once

#include "Common.h"

#include <atomic>
#include <thread>
#include <unordered_map>

namespace ds {

class WindowRescuer {
public:
    WindowRescuer() = default;
    ~WindowRescuer();

    WindowRescuer(const WindowRescuer&) = delete;
    WindowRescuer& operator=(const WindowRescuer&) = delete;

    // 'coveredDevice'  - the physical monitor dscomp hides.
    // 'segmentDevices' - the virtual monitors in config order; [0] (segment 1)
    //                    is where rescued windows go.
    // 'followLaunch'   - also open NEW windows on the segment the cursor was on
    //                    when they were created (i.e. where the app was launched).
    bool Start(const std::wstring& coveredDevice,
               const std::vector<std::wstring>& segmentDevices, bool followLaunch);
    void Stop();

    // Display topology changed (re-basing moves every rect): drop cached rects
    // and schedule a sweep of existing windows. Callable from any thread.
    void OnDisplayChange();

private:
    static void CALLBACK EventProc(HWINEVENTHOOK hook, DWORD event, HWND hwnd,
                                   LONG idObject, LONG idChild, DWORD thread,
                                   DWORD time);

    void ThreadMain();
    void HandleEvent(DWORD event, HWND hwnd, LONG idObject, LONG idChild);
    void FlushPending();
    // (Re)arm the sweep timer, so a burst of display changes yields one sweep.
    void ScheduleSweep(DWORD delayMs);
    // Evaluate every existing top-level window. The event hooks only see windows
    // that show or move after dscomp starts; windows already open on the
    // physical monitor when a split is applied would otherwise stay hidden.
    void SweepExisting();
    void RescueMinimized(HWND hwnd);
    // Launch-follow: remember where the cursor was when a top-level window was
    // created, then on its first show move it to that segment if needed.
    void RecordCreated(HWND hwnd);
    bool PlaceNewWindow(HWND hwnd);
    // Moves 'hwnd' onto segment 'target' (keeping its spot / maximized state).
    bool MoveToSegment(HWND hwnd, size_t target, RECT windowRect);
    // Apps that restore their saved position right after appearing (VS Code and
    // other Electron apps) undo a launch-follow move. For a few seconds after a
    // move, put the window back if it leaves its segment. Returns true if 'hwnd'
    // is under that guard (handled here, not by the rescuer).
    bool EnforceLaunchTarget(HWND hwnd);
    bool IsMovableAppWindow(HWND hwnd, RECT& windowRect) const;
    void MoveWindowTo(HWND hwnd, const RECT& place, bool maximized);
    void Evaluate(HWND hwnd);
    bool ShouldRescue(HWND hwnd, RECT& windowRect) const;
    bool RefreshRects();
    bool RateLimit(HWND hwnd);

    std::wstring m_coveredDevice;
    std::wstring m_targetDevice;
    std::vector<std::wstring> m_segmentDevices;
    bool m_followLaunch = false;

    std::thread        m_thread;
    std::atomic<DWORD> m_threadId{0};
    HANDLE             m_ready = nullptr;
    std::atomic<bool>  m_rectsDirty{true};

    // Everything below is touched only by the rescuer thread.
    HWINEVENTHOOK m_hookShow = nullptr;
    HWINEVENTHOOK m_hookMoveSizeEnd = nullptr;
    HWINEVENTHOOK m_hookLocation = nullptr;
    HWINEVENTHOOK m_hookForeground = nullptr;
    HWINEVENTHOOK m_hookCreate = nullptr;
    HWINEVENTHOOK m_hookUncloaked = nullptr;

    struct NewWindow {
        DWORD createdTick;
        POINT cursor;       // cursor position when the window was created
    };
    std::unordered_map<HWND, NewWindow> m_newWindows;

    struct LaunchGuard {
        size_t target;      // segment index the window was moved to
        DWORD  sinceTick;   // when it was first placed
        int    corrections; // times it has been moved back since
    };
    std::unordered_map<HWND, LaunchGuard> m_launchGuards;

    RECT  m_coveredRect = {};
    RECT  m_targetWork = {};
    std::vector<RECT> m_segmentRects;   // parallel to m_segmentDevices; empty
                                        // RECT when that monitor isn't present
    bool  m_rectsValid = false;
    DWORD m_rectsTick = 0;
    DWORD m_ownPid = 0;

    // Thread timer (no window). SetTimer generates the id for NULL-hwnd timers,
    // so it must be kept and fed back in to reset rather than create another.
    UINT_PTR m_debounceTimer = 0;
    UINT_PTR m_sweepTimer = 0;

    std::vector<HWND>               m_pending;      // debounced LOCATIONCHANGE
    std::unordered_map<HWND, DWORD> m_lastRescue;   // per-hwnd rate limit
};

} // namespace ds
