using System.Text.Json.Serialization;

namespace DesktopSplitter.Models;

/// <summary>%APPDATA%\DesktopSplitter\settings.json — last applied UI state.</summary>
public sealed class AppSettings
{
    [JsonPropertyName("physicalDevice")]
    public string PhysicalDevice { get; set; } = string.Empty;

    [JsonPropertyName("physicalFriendlyName")]
    public string PhysicalFriendlyName { get; set; } = string.Empty;

    [JsonPropertyName("layout")]
    public LayoutKind Layout { get; set; } = LayoutKind.TwoVertical;

    [JsonPropertyName("segments")]
    public List<SegmentSize> Segments { get; set; } = new();

    /// <summary>
    /// The GDI device name (<c>\\.\DISPLAYn</c>) that was Windows' primary display immediately
    /// BEFORE the last Apply. Revert restores primary to this monitor, which is not necessarily
    /// the monitor that got split — on a multi-monitor desk the user may have been splitting a
    /// secondary display.
    /// </summary>
    [JsonPropertyName("previousPrimaryDevice")]
    public string PreviousPrimaryDevice { get; set; } = string.Empty;

    [JsonPropertyName("previousPrimaryFriendlyName")]
    public string PreviousPrimaryFriendlyName { get; set; } = string.Empty;

    /// <summary>Device name of the virtual monitor that Apply promoted to primary (segment 1).</summary>
    [JsonPropertyName("appliedPrimaryDevice")]
    public string AppliedPrimaryDevice { get; set; } = string.Empty;

    /// <summary>
    /// User-scope intent: try to remove the physical monitor from the desktop during Apply.
    /// Mirrored to HKLM when we have rights (that copy is what a standalone dscomp run reads);
    /// the app itself passes --specialized so it never depends on the HKLM write succeeding.
    /// </summary>
    [JsonPropertyName("hidePhysicalDisplay")]
    public bool HidePhysicalDisplay { get; set; }

    /// <summary>
    /// The device we most recently turned monitor specialization ON for, so Revert — and
    /// crash recovery at next startup — knows exactly what to undo. Empty when we own nothing.
    /// </summary>
    [JsonPropertyName("specializedDevice")]
    public string SpecializedDevice { get; set; } = string.Empty;

    /// <summary>
    /// The MonitorIdentityHash recipe id proven to reproduce a real captured
    /// SystemSettingsAdminFlows.exe hash. Still unknown, so normally empty — learned hashes
    /// (below) are what actually drive the automatic route today.
    /// </summary>
    [JsonPropertyName("specializationHashRecipe")]
    public string SpecializationHashRecipe { get; set; } = string.Empty;

    /// <summary>
    /// Monitor identity hashes observed from real SystemSettingsAdminFlows.exe invocations,
    /// keyed by the monitor's device interface path (compared case-insensitively).
    ///
    /// A hash is only ever valid for the exact monitor it was captured from: passing the wrong
    /// one risks specializing a display in a state the Settings UI cannot undo. Never guess,
    /// never reuse another monitor's value.
    /// </summary>
    [JsonPropertyName("specializationHashes")]
    public Dictionary<string, string> SpecializationHashes { get; set; } = new();

    [JsonPropertyName("lastAppliedUtc")]
    public DateTime? LastAppliedUtc { get; set; }

    [JsonPropertyName("minimizeToTrayOnClose")]
    public bool MinimizeToTrayOnClose { get; set; } = true;

    /// <summary>Mirrors the HKCU Run entry. The registry stays the source of truth.</summary>
    [JsonPropertyName("startWithWindows")]
    public bool StartWithWindows { get; set; }

    /// <summary>Re-apply the saved configuration automatically when the app starts.</summary>
    [JsonPropertyName("applyOnStartup")]
    public bool ApplyOnStartup { get; set; }

    /// <summary>
    /// True while a split is applied; cleared when the user reverts deliberately. This is what
    /// separates "we were still split when we exited" from "they turned it off on purpose", so
    /// startup never resurrects something the user switched off.
    /// </summary>
    [JsonPropertyName("splitActiveOnExit")]
    public bool SplitActiveOnExit { get; set; }

    /// <summary>
    /// The monitor arrangement the user last had while split (e.g. after reordering screens in
    /// Windows' display settings). Apply restores it instead of the default "segments to the
    /// right of the physical monitor" placement when the same monitors and layout are in use.
    /// </summary>
    [JsonPropertyName("arrangement")]
    public SavedArrangement? Arrangement { get; set; }

    // Rendering (passed to the compositor through config.json).

    [JsonPropertyName("vsync")]
    public bool Vsync { get; set; } = true;

    [JsonPropertyName("lateLatch")]
    public bool LateLatch { get; set; } = true;

    [JsonPropertyName("lateLatchMarginMs")]
    public double LateLatchMarginMs { get; set; } = RenderSettings.DefaultLateLatchMarginMs;

    [JsonPropertyName("lateLatchAuto")]
    public bool LateLatchAuto { get; set; } = true;
}

public sealed class SegmentSize
{
    [JsonPropertyName("width")] public int Width { get; set; }
    [JsonPropertyName("height")] public int Height { get; set; }
}

/// <summary>Every monitor's position relative to segment 1, captured while a split was live.</summary>
public sealed class SavedArrangement
{
    [JsonPropertyName("layout")] public LayoutKind Layout { get; set; }

    /// <summary>Segment resolutions it was captured with; a different size means a different geometry.</summary>
    [JsonPropertyName("segments")] public List<SegmentSize> Segments { get; set; } = new();

    [JsonPropertyName("monitors")] public List<ArrangedMonitor> Monitors { get; set; } = new();

    [JsonPropertyName("capturedUtc")] public DateTime CapturedUtc { get; set; }
}

public sealed class ArrangedMonitor
{
    /// <summary>Segment index (0 = segment 1) for a virtual monitor; -1 for a real one.</summary>
    [JsonPropertyName("segment")] public int Segment { get; set; } = -1;

    /// <summary>Real monitors: the monitor's device interface path (stable per monitor + port).</summary>
    [JsonPropertyName("devicePath")] public string DevicePath { get; set; } = string.Empty;

    /// <summary>Real monitors: friendly name, the fallback identity when the path changed.</summary>
    [JsonPropertyName("name")] public string Name { get; set; } = string.Empty;

    /// <summary>Position relative to segment 1's top-left corner.</summary>
    [JsonPropertyName("x")] public int X { get; set; }
    [JsonPropertyName("y")] public int Y { get; set; }

    /// <summary>This monitor was Windows' primary display; Apply makes it primary again.</summary>
    [JsonPropertyName("primary")] public bool IsPrimary { get; set; }
}
