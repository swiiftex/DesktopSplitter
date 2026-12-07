using DesktopSplitter.Interop;
using DesktopSplitter.Models;
using static DesktopSplitter.Interop.DisplayArranger;

namespace DesktopSplitter.Services;

/// <summary>
/// Remembers how the user arranged their monitors while split (Windows display settings →
/// drag the screens around) and puts that arrangement back on the next Apply, including the
/// automatic re-apply at login. Without this, every Apply placed the segments to the right
/// of the physical monitor and the user's arrangement was lost.
///
/// Positions are stored relative to segment 1, so re-basing the desktop (Windows moving the
/// origin when the primary changes) never invalidates them.
/// </summary>
public static class ArrangementStore
{
    /// <summary>
    /// Captures the live arrangement into settings.json when a split is fully up. Safe to call
    /// at any time: it does nothing unless every segment's virtual monitor is present.
    /// </summary>
    public static bool TryCaptureLive(Action<string>? log = null)
    {
        try
        {
            AppSettings? settings = SettingsStore.Load();
            if (settings is null || settings.Segments.Count == 0) return false;

            SavedArrangement? captured = Capture(settings, DisplayConfig.Enumerate());
            if (captured is null) return false;
            if (SameMonitors(settings.Arrangement, captured)) return true;   // nothing moved

            settings.Arrangement = captured;
            SettingsStore.Save(settings);
            log?.Invoke($"Saved the monitor arrangement ({captured.Monitors.Count} monitors).");
            return true;
        }
        catch
        {
            return false;   // bookkeeping must never break a display operation
        }
    }

    /// <summary>Pure: the arrangement of <paramref name="monitors"/>, or null if no split is fully up.</summary>
    public static SavedArrangement? Capture(AppSettings settings, IReadOnlyList<MonitorInfo> monitors)
    {
        int segmentCount = settings.Segments.Count;
        var virtuals = monitors.Where(m => m.IsDeskSplitVirtual).ToList();
        if (virtuals.Count != segmentCount) return null;

        // Each segment exactly once, identified by the driver-stamped EDID serial.
        var bySegment = new MonitorInfo?[segmentCount];
        foreach (MonitorInfo v in virtuals)
        {
            int i = v.DeskSplitMonitorIndex;
            if (i < 0 || i >= segmentCount || bySegment[i] is not null) return null;
            bySegment[i] = v;
        }

        MonitorInfo origin = bySegment[0]!;
        var arranged = new List<ArrangedMonitor>();
        for (int i = 0; i < segmentCount; i++)
        {
            arranged.Add(new ArrangedMonitor
            {
                Segment = i,
                X = bySegment[i]!.PositionX - origin.PositionX,
                Y = bySegment[i]!.PositionY - origin.PositionY,
                IsPrimary = bySegment[i]!.IsPrimary,
            });
        }

        foreach (MonitorInfo m in monitors.Where(m => !m.IsDeskSplitVirtual))
        {
            if (string.IsNullOrEmpty(m.MonitorDevicePath) && string.IsNullOrEmpty(m.FriendlyName)) return null;
            arranged.Add(new ArrangedMonitor
            {
                Segment = -1,
                DevicePath = m.MonitorDevicePath,
                Name = m.FriendlyName,
                X = m.PositionX - origin.PositionX,
                Y = m.PositionY - origin.PositionY,
                IsPrimary = m.IsPrimary,
            });
        }

        return new SavedArrangement
        {
            Layout = settings.Layout,
            Segments = settings.Segments.Select(s => new SegmentSize { Width = s.Width, Height = s.Height }).ToList(),
            Monitors = arranged,
            CapturedUtc = DateTime.UtcNow,
        };
    }

    /// <summary>
    /// Pure: the full desktop layout that restores <paramref name="saved"/>, with the saved
    /// primary monitor primary at the origin — or null when it does not fit what is connected
    /// now (different layout, segment sizes or monitors), in which case the caller uses the
    /// default placement. The primary is never the covered physical monitor (the shell would
    /// draw the Start menu and dialogs underneath the split); segment 1 takes over then, and
    /// also when the saved arrangement predates remembering the primary.
    /// </summary>
    /// <param name="current">Every active monitor right now.</param>
    /// <param name="virtualMonitors">The virtual monitors in SEGMENT order.</param>
    /// <param name="coveredDevice">The physical monitor being split.</param>
    public static IReadOnlyList<MonitorPlacement>? TryCompose(
        SavedArrangement? saved,
        LayoutKind layout,
        IReadOnlyList<(int Width, int Height)> resolutions,
        IReadOnlyList<MonitorInfo> current,
        IReadOnlyList<MonitorInfo> virtualMonitors,
        int virtualRefreshHz,
        string coveredDevice)
    {
        string? savedPrimary = null;
        if (saved is null || saved.Layout != layout) return null;
        if (saved.Segments.Count != resolutions.Count || virtualMonitors.Count != resolutions.Count) return null;
        for (int i = 0; i < resolutions.Count; i++)
        {
            if (saved.Segments[i].Width != resolutions[i].Width ||
                saved.Segments[i].Height != resolutions[i].Height) return null;
        }

        var placements = new List<MonitorPlacement>();

        // Virtual monitors: by segment index.
        for (int i = 0; i < virtualMonitors.Count; i++)
        {
            ArrangedMonitor? a = saved.Monitors.FirstOrDefault(m => m.Segment == i);
            if (a is null) return null;
            placements.Add(new MonitorPlacement(virtualMonitors[i].DeviceName, resolutions[i].Width,
                                                resolutions[i].Height, a.X, a.Y, virtualRefreshHz, false));
            if (a.IsPrimary) savedPrimary = virtualMonitors[i].DeviceName;
        }

        // Real monitors: the same set must be connected, matched by device path, then by name.
        var savedReal = saved.Monitors.Where(m => m.Segment < 0).ToList();
        var virtualNames = virtualMonitors.Select(v => v.DeviceName).ToHashSet(StringComparer.OrdinalIgnoreCase);
        var currentReal = current.Where(m => !m.IsDeskSplitVirtual && !virtualNames.Contains(m.DeviceName)).ToList();
        if (savedReal.Count != currentReal.Count) return null;

        var unmatched = new List<ArrangedMonitor>(savedReal);
        foreach (MonitorInfo m in currentReal)
        {
            ArrangedMonitor? a =
                unmatched.FirstOrDefault(s => !string.IsNullOrEmpty(s.DevicePath) &&
                                              string.Equals(s.DevicePath, m.MonitorDevicePath, StringComparison.OrdinalIgnoreCase))
                ?? (unmatched.Count(s => string.Equals(s.Name, m.FriendlyName, StringComparison.OrdinalIgnoreCase)) == 1
                    ? unmatched.First(s => string.Equals(s.Name, m.FriendlyName, StringComparison.OrdinalIgnoreCase))
                    : null);
            if (a is null) return null;
            unmatched.Remove(a);
            placements.Add(new MonitorPlacement(m.DeviceName, m.CurrentWidth, m.CurrentHeight, a.X, a.Y, 0, false));
            if (a.IsPrimary) savedPrimary = m.DeviceName;
        }

        // A real monitor whose resolution changed since the capture can now overlap a
        // neighbour; Windows would shuffle things unpredictably, so use the default instead.
        for (int i = 0; i < placements.Count; i++)
        {
            for (int j = i + 1; j < placements.Count; j++)
            {
                if (Overlaps(placements[i], placements[j])) return null;
            }
        }

        string primary = savedPrimary is not null &&
                         !string.Equals(savedPrimary, coveredDevice, StringComparison.OrdinalIgnoreCase)
            ? savedPrimary
            : virtualMonitors[0].DeviceName;
        return RebaseToPrimary(placements, primary);
    }

    private static bool Overlaps(MonitorPlacement a, MonitorPlacement b)
        => a.X < b.X + b.Width && b.X < a.X + a.Width &&
           a.Y < b.Y + b.Height && b.Y < a.Y + a.Height;

    private static bool SameMonitors(SavedArrangement? a, SavedArrangement b)
    {
        if (a is null || a.Layout != b.Layout || a.Monitors.Count != b.Monitors.Count) return false;
        if (a.Segments.Count != b.Segments.Count) return false;
        for (int i = 0; i < a.Segments.Count; i++)
        {
            if (a.Segments[i].Width != b.Segments[i].Width || a.Segments[i].Height != b.Segments[i].Height) return false;
        }
        for (int i = 0; i < a.Monitors.Count; i++)
        {
            ArrangedMonitor x = a.Monitors[i], y = b.Monitors[i];
            if (x.Segment != y.Segment || x.X != y.X || x.Y != y.Y || x.IsPrimary != y.IsPrimary ||
                !string.Equals(x.DevicePath, y.DevicePath, StringComparison.OrdinalIgnoreCase)) return false;
        }
        return true;
    }
}
