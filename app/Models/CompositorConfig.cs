using System.Text.Json.Serialization;

namespace DesktopSplitter.Models;

/// <summary>
/// %ProgramData%\DesktopSplitter\config.json — control app -> compositor.
/// Schema is fixed by docs/ARCHITECTURE.md; do not rename members.
/// </summary>
public sealed class CompositorConfig
{
    [JsonPropertyName("physicalDevice")]
    public string PhysicalDevice { get; set; } = string.Empty;

    [JsonPropertyName("refreshMillihertz")]
    public uint RefreshMillihertz { get; set; }

    [JsonPropertyName("segments")]
    public List<CompositorSegment> Segments { get; set; } = new();

    // Rendering (optional for the compositor; it defaults to the same values).

    /// <summary>Present on v-blank. Off = tearing, about a frame less latency.</summary>
    [JsonPropertyName("vsync")]
    public bool Vsync { get; set; } = true;

    /// <summary>Draw just before each v-blank instead of right after the previous one.</summary>
    [JsonPropertyName("lateLatch")]
    public bool LateLatch { get; set; } = true;

    /// <summary>How long before the v-blank to draw. Smaller = fresher cursor, more risk of a missed refresh.</summary>
    [JsonPropertyName("lateLatchMarginMs")]
    public double LateLatchMarginMs { get; set; } = RenderSettings.DefaultLateLatchMarginMs;

    /// <summary>Raise the margin automatically when a refresh is missed.</summary>
    [JsonPropertyName("lateLatchAuto")]
    public bool LateLatchAuto { get; set; } = true;

    public void ApplyRenderSettings(AppSettings? settings)
    {
        if (settings is null) return;
        Vsync = settings.Vsync;
        LateLatch = settings.LateLatch;
        LateLatchMarginMs = RenderSettings.ClampMargin(settings.LateLatchMarginMs);
        LateLatchAuto = settings.LateLatchAuto;
    }
}

public static class RenderSettings
{
    public const double DefaultLateLatchMarginMs = 4.0;
    public const double MinLateLatchMarginMs = 0.5;
    public const double MaxLateLatchMarginMs = 50.0;

    public static double ClampMargin(double ms)
        => double.IsFinite(ms) ? Math.Clamp(ms, MinLateLatchMarginMs, MaxLateLatchMarginMs)
                               : DefaultLateLatchMarginMs;
}

public sealed class CompositorSegment
{
    [JsonPropertyName("virtualDevice")]
    public string VirtualDevice { get; set; } = string.Empty;

    [JsonPropertyName("width")]
    public int Width { get; set; }

    [JsonPropertyName("height")]
    public int Height { get; set; }

    [JsonPropertyName("physRect")]
    public CompositorRect PhysRect { get; set; } = new();
}

public sealed class CompositorRect
{
    [JsonPropertyName("x")] public int X { get; set; }
    [JsonPropertyName("y")] public int Y { get; set; }
    [JsonPropertyName("w")] public int W { get; set; }
    [JsonPropertyName("h")] public int H { get; set; }

    public static CompositorRect From(PixelRect r) => new() { X = r.X, Y = r.Y, W = r.W, H = r.H };
}
