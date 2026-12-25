using System.Text.Json;
using Rewind.Preview;
using Xunit;

namespace ReplayUiChecks;

public sealed class CaptureSettingsAndApplicationTests
{
    private static CaptureSettings CreateDefaultSettings(string storageRoot) =>
        new(@"\\.\DISPLAY2", 120, 120, 30, storageRoot);

    [Fact]
    public void CaptureSettingsSurviveRestart()
    {
        using var temp = new TempDirectory("rewind-settings");
        temp.EnsureCreated();
        var settingsFile = new CaptureSettingsFile(temp.Combine("settings.json"));
        CaptureSettings settings = CreateDefaultSettings(temp.Path);

        settingsFile.Save(settings);
        Assert.Equal(settings, settingsFile.Load());
    }

    [Fact]
    public void InvalidReplayCannotReplaceSavedSettings()
    {
        using var temp = new TempDirectory("rewind-settings-invalid");
        temp.EnsureCreated();
        var settingsFile = new CaptureSettingsFile(temp.Combine("settings.json"));
        CaptureSettings settings = CreateDefaultSettings(temp.Path);

        settingsFile.Save(settings);
        Assert.Throws<ArgumentException>(() => settingsFile.Save(settings with { ReplaySeconds = 150 }));
        Assert.Equal(settings, settingsFile.Load());
    }

    [Fact]
    public void TimelineMarkersDefaultAndAudioChoiceSurviveRestart()
    {
        using var temp = new TempDirectory("rewind-settings-markers");
        temp.EnsureCreated();
        var settingsFile = new CaptureSettingsFile(temp.Combine("settings.json"));
        CaptureSettings withMarkers = CreateDefaultSettings(temp.Path) with
        {
            HistorySeconds = 600,
            ReplaySeconds = 300,
            ReplayMarkers = [90, 300, 600],
            CaptureSystemAudio = true,
        };

        settingsFile.Save(withMarkers);
        CaptureSettings restored = settingsFile.Load()!;

        Assert.Equal(300, restored.ReplaySeconds);
        Assert.NotNull(restored.ReplayMarkers);
        Assert.Equal([90, 300, 600], restored.ReplayMarkers);
        Assert.True(restored.CaptureSystemAudio);
    }

    [Fact]
    public void SelectedMicrophoneSurvivesRestart()
    {
        using var temp = new TempDirectory("rewind-settings-mic");
        temp.EnsureCreated();
        var settingsFile = new CaptureSettingsFile(temp.Combine("settings.json"));
        CaptureSettings withMicrophone = CreateDefaultSettings(temp.Path) with
        {
            CaptureMicrophone = true,
            MicrophoneDeviceId = "{capture-headset-stable-id}",
        };

        settingsFile.Save(withMicrophone);
        CaptureSettings audioRestored = settingsFile.Load()!;

        Assert.True(audioRestored.CaptureMicrophone);
        Assert.Equal("{capture-headset-stable-id}", audioRestored.MicrophoneDeviceId);
    }

    [Fact]
    public void PendingChangesCompareValuesIncludingRestoredMarkers()
    {
        using var temp = new TempDirectory("rewind-settings-pending");
        temp.EnsureCreated();
        var settingsFile = new CaptureSettingsFile(temp.Combine("settings.json"));
        CaptureSettings withMarkers = CreateDefaultSettings(temp.Path) with
        {
            HistorySeconds = 600,
            ReplaySeconds = 300,
            ReplayMarkers = [90, 300, 600],
            CaptureSystemAudio = true,
        };

        settingsFile.Save(withMarkers);
        CaptureSettings sameValues = settingsFile.Load()!;

        Assert.True(withMarkers.HasSameValues(sameValues));
        Assert.False(withMarkers.HasSameValues(sameValues with { MonitorDeviceName = @"\\.\DISPLAY3" }));
        Assert.False(withMarkers.HasSameValues(sameValues with { Fps = 60 }));
    }

    [Fact]
    public void ScreenOffSurvivesRestart()
    {
        using var temp = new TempDirectory("rewind-settings-screenoff");
        temp.EnsureCreated();
        var settingsFile = new CaptureSettingsFile(temp.Combine("settings.json"));
        CaptureSettings settings = CreateDefaultSettings(temp.Path);
        CaptureSettings screenDisabled = settings with { CaptureVideo = false };

        settingsFile.Save(screenDisabled);
        CaptureSettings loaded = settingsFile.Load()!;

        Assert.False(loaded.CaptureVideo);
        Assert.False(settings.HasSameValues(loaded));
    }

    [Fact]
    public void ExistingSettingsKeepScreenEnabled()
    {
        using var temp = new TempDirectory("rewind-settings-legacy");
        temp.EnsureCreated();
        string path = temp.Combine("settings.json");
        var settingsFile = new CaptureSettingsFile(path);
        CaptureSettings settings = CreateDefaultSettings(temp.Path);

        File.WriteAllText(path, JsonSerializer.Serialize(settings).Replace(",\"CaptureVideo\":true", "", StringComparison.Ordinal));
        Assert.True(settingsFile.Load()!.CaptureVideo);
    }

    [Fact]
    public void ShadowPlayPreservesExistingArchiveRoutesAndFilenameFormat()
    {
        using var temp = new TempDirectory("rewind-shadowplay");
        string archive = temp.Combine("NVIDIA");
        string desktop = Path.Combine(archive, "Desktop");
        string game = Path.Combine(archive, "Deadlock");
        Directory.CreateDirectory(desktop);
        Directory.CreateDirectory(game);
        string original = Path.Combine(desktop, "Yandex Browser 2025.07.09 - 22.48.31.03.DVR.mp4");
        File.WriteAllText(original, "original");

        var normal = new CaptureSettings("DISPLAY1", 30, 90, 30, temp.Combine("Rewind"), FileNameFormat: "{app}_{n}");
        CaptureSettings mode = normal with { ShadowPlayDirectory = archive };
        var settingsFile = new CaptureSettingsFile(temp.Combine("settings.json"));
        settingsFile.Save(mode);

        Assert.True(mode.HasSameValues(settingsFile.Load()));
        Assert.Equal(Path.Combine(normal.StorageRoot, "Clips", "Deadlock"), normal.ResolveReplayFolder("Deadlock"));
        Assert.Equal(game, mode.ResolveReplayFolder("Deadlock"));
        Assert.Equal(desktop, mode.ResolveReplayFolder("Yandex Browser"));
        Assert.Equal(Path.Combine(archive, "Yandex"), mode.ResolveReplayFolder("Yandex"));
        Assert.Equal(ReplayFileName.DefaultFormat, mode.EffectiveFileNameFormat);
        Assert.Equal(normal.FileNameFormat, (mode with { ShadowPlayDirectory = null }).EffectiveFileNameFormat);
        Assert.Equal("original", File.ReadAllText(original));
    }

    [Fact]
    public void SimultaneousMonitorProfilesAndIndependentQualitySurviveRestart()
    {
        using var temp = new TempDirectory("rewind-multi");
        string path = temp.Combine("settings.json");
        MonitorRecordingProfile[] profiles =
        [
            new MonitorRecordingProfile("DISPLAY1", true, 120, 0),
            new MonitorRecordingProfile("DISPLAY2", true, 30, 720),
        ];
        var settings = new CaptureSettings("DISPLAY1", 120, 120, 60, Path.GetTempPath(), MonitorProfiles: profiles);
        var file = new CaptureSettingsFile(path);

        file.Save(settings);
        CaptureSettings loaded = file.Load()!;

        Assert.True(settings.HasSameValues(loaded));
        Assert.Equal(2, loaded.ResolveMonitorProfiles().Count(profile => profile.Enabled));
        Assert.Equal((1280, 720), loaded.ResolveMonitorProfiles()[1].OutputSize(1920, 1080));
        Assert.False(settings.HasSameValues(loaded with { MonitorProfiles = [profiles[0], profiles[1] with { Fps = 60 }] }));
    }

    [Fact]
    public void RecordingOutputIsCappedAt1440p()
    {
        Assert.Equal((2560, 1440), new MonitorRecordingProfile("DISPLAY1", true, 120).OutputSize(3840, 2160));
        Assert.Equal((1920, 1080), new MonitorRecordingProfile("DISPLAY1", true, 120, 1080).OutputSize(2560, 1440));
    }

    [Fact]
    public void UltrawideProfilesClampToH264Limit()
    {
        (int width, int height) = new MonitorRecordingProfile("DISPLAY1", true, 120).OutputSize(5120, 1440);
        Assert.True(width <= CaptureSettings.MaxH264Dimension);
        Assert.True(height <= CaptureSettings.MaxH264Dimension);
        Assert.Equal(0, width & 1);
        Assert.Equal(0, height & 1);
        Assert.Equal((2, 2), new MonitorRecordingProfile("DISPLAY1", true, 120).OutputSize(0, 0));
    }

    [Fact]
    public void VideoCodecDefaultsToAutoAndRoundTrips()
    {
        using var temp = new TempDirectory("rewind-settings-codec");
        temp.EnsureCreated();
        string path = temp.Combine("settings.json");
        var settingsFile = new CaptureSettingsFile(path);
        CaptureSettings defaults = CreateDefaultSettings(temp.Path);

        Assert.Equal("auto", defaults.VideoCodec);
        File.WriteAllText(path, JsonSerializer.Serialize(defaults).Replace(",\"VideoCodec\":\"auto\"", "", StringComparison.Ordinal));
        Assert.Equal("auto", settingsFile.Load()!.VideoCodec);

        foreach (string codec in new[] { "auto", "h264", "hevc", "av1" })
        {
            CaptureSettings updated = defaults with { VideoCodec = codec };
            settingsFile.Save(updated);
            CaptureSettings loaded = settingsFile.Load()!;
            Assert.Equal(codec, loaded.VideoCodec);
            Assert.True(updated.HasSameValues(loaded));
        }

        Assert.False(defaults.HasSameValues(defaults with { VideoCodec = "hevc" }));
        Assert.Throws<ArgumentException>(() => settingsFile.Save(defaults with { VideoCodec = "vp9" }));
        Assert.Throws<ArgumentException>(() => settingsFile.Save(defaults with { VideoCodec = "" }));
    }

    [Fact]
    public void ResolveVideoCodecPrefersHevcWhenSupported()
    {
        Assert.Equal("hevc", CaptureSettings.ResolveVideoCodec("auto", hevcSupported: true));
        Assert.Equal("h264", CaptureSettings.ResolveVideoCodec("auto", hevcSupported: false));
        Assert.Equal("h264", CaptureSettings.ResolveVideoCodec("h264", hevcSupported: true));
        Assert.Equal("hevc", CaptureSettings.ResolveVideoCodec("hevc", hevcSupported: false));
        Assert.Equal("av1", CaptureSettings.ResolveVideoCodec("av1", hevcSupported: true));
    }

    [Fact]
    public void HevcAndAv1Allow4KAndUltrawideUpTo8192()
    {
        var nativeProfile = new MonitorRecordingProfile("DISPLAY1", true, 120, OutputHeight: 0);
        var uhdProfile = new MonitorRecordingProfile("DISPLAY1", true, 60, OutputHeight: 2160);
        uhdProfile.Validate();

        foreach (string codec in new[] { "hevc", "av1" })
        {
            Assert.Equal((3840, 2160), nativeProfile.OutputSize(3840, 2160, codec));
            Assert.Equal((3840, 2160), uhdProfile.OutputSize(3840, 2160, codec));
            Assert.Equal((5120, 1440), nativeProfile.OutputSize(5120, 1440, codec));
            Assert.Equal((7680, 4320), nativeProfile.OutputSize(7680, 4320, codec));
            (int clampedW, int clampedH, bool clamped) = CaptureSettings.ClampOutputSize(10240, 2880, codec);
            Assert.True(clamped);
            Assert.Equal((8192, 2304), (clampedW, clampedH));
        }

        Assert.Equal((2560, 1440), uhdProfile.OutputSize(3840, 2160, "h264"));
        (int h264W, int h264H, bool h264Clamped) = CaptureSettings.ClampOutputSize(5120, 1440, "h264");
        Assert.True(h264Clamped);
        Assert.Equal((4096, 1152), (h264W, h264H));
    }

    [Fact]
    public void MinecraftReplayUsesGameNameInsteadOfJavaRuntime()
    {
        Assert.Equal("Minecraft", CaptureApplication.ResolveName("javaw", "OpenJDK Platform 25.0.5", "GLFW30", "Minecraft* 26.2 - Private world"));
    }

    [Fact]
    public void MinecraftLauncherIsNotMistakenForGame()
    {
        Assert.Equal("OpenJDK Platform 25.0.5", CaptureApplication.ResolveName("javaw", "OpenJDK Platform 25.0.5", "GLFW30", "Minecraft Launcher - Private profile"));
    }

    [Fact]
    public void GameNamesPreserveOtherProductsAndNeverIncludePrivateWindowTitles()
    {
        (string Executable, string? Product, string? WindowClass, string? Title, string Expected)[] cases =
        [
            ("java", "Java(TM) Platform SE binary", "LWJGL", "Minecraft 1.7.10 - Private server", "Minecraft"),
            ("JAVAW", null, "GLFW30", "Minecraft", "Minecraft"),
            ("javaw", "OpenJDK Platform", "SunAwtFrame", "Minecraft 26.2 - Private document", "OpenJDK Platform"),
            ("javaw", "OpenJDK Platform", "GLFW30", "Private document", "OpenJDK Platform"),
            ("notes", "Notes", "GLFW30", "Minecraft 26.2 - Private document", "Notes"),
            ("game", "Unreal Engine", null, null, "game"),
            ("game", null, null, null, "game"),
        ];

        foreach (var (executable, product, windowClass, title, expected) in cases)
            Assert.Equal(expected, CaptureApplication.ResolveName(executable, product, windowClass, title));
    }

    [Fact]
    public void NullForegroundWindowResolvesToDesktop()
    {
        Assert.Equal("Desktop", CaptureApplication.Read(0).Name);
    }
}
