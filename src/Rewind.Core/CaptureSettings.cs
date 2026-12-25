using System.Buffers;
using System.IO;
using System.Text.Json;

namespace Rewind.Preview;

public sealed record MonitorRecordingProfile(string DeviceName, bool Enabled, int Fps = 30, int OutputHeight = 0, string? Identity = null)
{
    public const int MaxH264Dimension = 4096;
    public const int MaxHighResDimension = 8192;

    public static bool IsHighResCodec(string? codec) =>
        string.Equals(codec, "hevc", StringComparison.OrdinalIgnoreCase) ||
        string.Equals(codec, "av1", StringComparison.OrdinalIgnoreCase);

    public static int MaxDimensionForCodec(string? codec) =>
        IsHighResCodec(codec) ? MaxHighResDimension : MaxH264Dimension;

    public static int MaxHeightForCodec(string? codec) =>
        IsHighResCodec(codec) ? MaxHighResDimension : 1440;

    public static (int Width, int Height, bool ClampedForH264) ClampOutputSize(int width, int height) =>
        ClampOutputSize(width, height, "h264");

    public static (int Width, int Height, bool Clamped) ClampOutputSize(int width, int height, string codec)
    {
        if (width <= 0 || height <= 0) return (2, 2, false);
        int maxDimension = MaxDimensionForCodec(codec);
        int longest = Math.Max(width, height);
        bool clamped = longest > maxDimension;
        if (clamped)
        {
            double scale = maxDimension / (double)longest;
            int scaledWidth = Math.Clamp((int)Math.Round(width * scale / 2.0) * 2, 2, maxDimension);
            int scaledHeight = Math.Clamp((int)Math.Round(height * scale / 2.0) * 2, 2, maxDimension);
            return (scaledWidth, scaledHeight, true);
        }
        int evenWidth = Math.Clamp((int)Math.Round(width / 2.0) * 2, 2, maxDimension);
        int evenHeight = Math.Clamp((int)Math.Round(height / 2.0) * 2, 2, maxDimension);
        return (evenWidth, evenHeight, false);
    }

    public (int Width, int Height) OutputSize(int nativeWidth, int nativeHeight, string codec = "h264")
    {
        if (nativeWidth <= 0 || nativeHeight <= 0) return (2, 2);
        int maxHeight = MaxHeightForCodec(codec);
        int height = Math.Min(maxHeight, OutputHeight == 0 ? nativeHeight : Math.Min(OutputHeight, nativeHeight));
        int rawWidth = Math.Max(2, (int)Math.Round(nativeWidth * (double)height / nativeHeight / 2.0) * 2);
        int rawHeight = Math.Max(2, height / 2 * 2);
        (int clampedWidth, int clampedHeight, _) = ClampOutputSize(rawWidth, rawHeight, codec);
        return (clampedWidth, clampedHeight);
    }
    public void Validate()
    {
        if (string.IsNullOrWhiteSpace(DeviceName) || Fps is not (30 or 60 or 120) || OutputHeight is not (0 or 360 or 480 or 720 or 1080 or 1440 or 2160))
            throw new ArgumentException(Localization.Text("Message.InvalidMonitorProfile"));
    }
}

public sealed record CaptureSettings(string MonitorDeviceName, int Fps, int HistorySeconds, int ReplaySeconds, string StorageRoot,
    string? MonitorIdentity = null, int[]? ReplayMarkers = null, bool CaptureSystemAudio = true,
    bool CaptureMicrophone = true, string? MicrophoneDeviceId = null, bool SeparateDiscord = true, bool CaptureVideo = true,
    int? PreferredReplaySeconds = null, MonitorRecordingProfile[]? MonitorProfiles = null, string FileNameFormat = ReplayFileName.DefaultFormat)
{
    public const int MaxH264Dimension = MonitorRecordingProfile.MaxH264Dimension;
    public const int MaxHighResDimension = MonitorRecordingProfile.MaxHighResDimension;
    public static (int Width, int Height, bool ClampedForH264) ClampOutputSize(int width, int height) =>
        MonitorRecordingProfile.ClampOutputSize(width, height);
    public static (int Width, int Height, bool Clamped) ClampOutputSize(int width, int height, string codec) =>
        MonitorRecordingProfile.ClampOutputSize(width, height, codec);
    public static string ResolveVideoCodec(string? requested, bool hevcSupported) => requested switch
    {
        "h264" or "hevc" or "av1" => requested,
        _ => hevcSupported ? "hevc" : "h264",
    };
    public string? ShadowPlayDirectory { get; init; }
    public string VideoCodec { get; init; } = "auto";

    internal string EffectiveFileNameFormat => ShadowPlayDirectory is null ? FileNameFormat : ReplayFileName.DefaultFormat;

    internal string ResolveReplayFolder(string application)
    {
        string name = ReplayFileName.ApplicationFolder(application);
        if (ShadowPlayDirectory is not string archive)
            return Path.Combine(StorageRoot, "Clips", name);

        string applicationFolder = Path.Combine(archive, name);
        string desktopFolder = Path.Combine(archive, "Desktop");
        if (Directory.Exists(applicationFolder) || !Directory.Exists(desktopFolder))
            return applicationFolder;

        string prefix = name + " ";
        var options = new EnumerationOptions { IgnoreInaccessible = true, AttributesToSkip = FileAttributes.ReparsePoint };
        foreach (string file in Directory.EnumerateFiles(desktopFolder, "*.DVR.mp4", options))
        {
            string filename = Path.GetFileName(file);
            if (filename.StartsWith(prefix, StringComparison.OrdinalIgnoreCase) &&
                DateTime.TryParseExact(filename[prefix.Length..], "yyyy.MM.dd - HH.mm.ss.ff'.DVR.mp4'",
                    System.Globalization.CultureInfo.InvariantCulture, System.Globalization.DateTimeStyles.None, out _))
                return desktopFolder;
        }
        return applicationFolder;
    }

    public IReadOnlyList<MonitorRecordingProfile> ResolveMonitorProfiles() => MonitorProfiles ??
        [new MonitorRecordingProfile(MonitorDeviceName, CaptureVideo, Fps, 0, MonitorIdentity)];
    public bool HasSameValues(CaptureSettings? other) => other is not null &&
        (this with { ReplayMarkers = null, MonitorProfiles = null }) == (other with { ReplayMarkers = null, MonitorProfiles = null }) &&
        (ReplayMarkers ?? []).Order().SequenceEqual((other.ReplayMarkers ?? []).Order()) &&
        ResolveMonitorProfiles().OrderBy(profile => profile.DeviceName).SequenceEqual(other.ResolveMonitorProfiles().OrderBy(profile => profile.DeviceName));

    private static readonly SearchValues<char> InvalidPathChars = SearchValues.Create(Path.GetInvalidPathChars());
    private static readonly SearchValues<char> InvalidRootChars = SearchValues.Create("<>\"|*?");
    private static readonly SearchValues<char> InvalidPathSegmentChars = SearchValues.Create("<>:\"|?*");

    private static bool IsValidAbsoluteDirectory(string? directory)
    {
        if (string.IsNullOrWhiteSpace(directory) || !Path.IsPathFullyQualified(directory))
            return false;
        if (directory.AsSpan().ContainsAny(InvalidPathChars) || directory.Any(char.IsControl))
            return false;
        string? root = Path.GetPathRoot(directory);
        if (string.IsNullOrEmpty(root))
            return false;
        if (root.StartsWith(@"\\", StringComparison.Ordinal) || root.StartsWith("//", StringComparison.Ordinal))
        {
            if (root.StartsWith(@"\\?\", StringComparison.Ordinal))
            {
                if (root.AsSpan(4).ContainsAny(InvalidRootChars))
                    return false;
            }
            else
            {
                ReadOnlySpan<char> unc = root.AsSpan(2);
                int separator = unc.IndexOfAny('\\', '/');
                if (separator <= 0 || separator == unc.Length - 1 || unc.ContainsAny(InvalidPathSegmentChars))
                    return false;
            }
        }
        else if (root.AsSpan().ContainsAny(InvalidRootChars))
        {
            return false;
        }
        if (directory.AsSpan(root.Length).ContainsAny(InvalidPathSegmentChars))
            return false;
        try
        {
            _ = Path.GetFullPath(directory);
            return true;
        }
        catch (Exception error) when (error is ArgumentException or NotSupportedException or PathTooLongException)
        {
            return false;
        }
    }

    public void Validate()
    {
        ReplayFileName.Validate(FileNameFormat);
        if (string.IsNullOrWhiteSpace(MonitorDeviceName)) throw new ArgumentException(Localization.Text("Message.NoScreenIsSelectedForRecording"));
        if (Fps is not (30 or 60 or 120)) throw new ArgumentException(Localization.Text("Message.FrameRateMustBe3060Or120Fps"));
        if (HistorySeconds is < 4 or > 900) throw new ArgumentException(Localization.Text("Message.HistoryMustBeBetween4And900Seconds"));
        if (ReplaySeconds < 1 || ReplaySeconds > HistorySeconds) throw new ArgumentException(Localization.Text("Message.TheReplayMustFitWithinTheHistory"));
        if (PreferredReplaySeconds is < 1 or > 900) throw new ArgumentException(Localization.Text("Message.TheDefaultMarkerMustBeBetween001And1500"));
        if (ReplayMarkers is not null) _ = new ReplayIntervals(HistorySeconds, ReplayMarkers, PreferredReplaySeconds ?? ReplaySeconds);
        if (!IsValidAbsoluteDirectory(StorageRoot)) throw new ArgumentException(Localization.Text("Message.TheStorageFolderPathIsIncomplete"));
        if (ShadowPlayDirectory is not null && !IsValidAbsoluteDirectory(ShadowPlayDirectory))
            throw new ArgumentException(Localization.Text("Message.TheShadowplayFolderPathIsInvalid"));
        if (VideoCodec is not ("auto" or "h264" or "hevc" or "av1"))
            throw new ArgumentException(Localization.Text("Message.InvalidVideoCodec"));
        foreach (MonitorRecordingProfile profile in ResolveMonitorProfiles()) profile.Validate();
        if (ResolveMonitorProfiles().Select(profile => profile.Identity ?? profile.DeviceName).Distinct().Count() != ResolveMonitorProfiles().Count)
            throw new ArgumentException(Localization.Text("Message.TheMonitorIsListedTwice"));
        if (MonitorProfiles is not null && MonitorProfiles.Any(profile => profile.Enabled) != CaptureVideo)
            throw new ArgumentException(Localization.Text("Message.TheRecordingStateDoesNotMatchTheSelectedScreens"));
    }
}

public sealed class CaptureSettingsFile(string path)
{
    private static readonly JsonSerializerOptions JsonOptions = new() { WriteIndented = true };

    public CaptureSettings? Load()
    {
        if (!File.Exists(path)) return null;
        CaptureSettings value = JsonSerializer.Deserialize<CaptureSettings>(File.ReadAllText(path))
            ?? throw new InvalidDataException(Localization.Text("Message.CouldNotReadSettings"));
        value.Validate();
        return value;
    }

    public void Save(CaptureSettings value)
    {
        value.Validate();
        Directory.CreateDirectory(Path.GetDirectoryName(Path.GetFullPath(path))!);
        string temporary = path + "." + Guid.NewGuid().ToString("N") + ".tmp";
        try
        {
            File.WriteAllText(temporary, JsonSerializer.Serialize(value, JsonOptions));
            File.Move(temporary, path, overwrite: true);
        }
        finally
        {
            try
            {
                if (File.Exists(temporary)) File.Delete(temporary);
            }
            catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
            {
            }
        }
    }
}
