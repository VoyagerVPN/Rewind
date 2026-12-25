using System.Text;
using Rewind.Preview;
using Xunit;

namespace ReplayUiChecks;

public sealed class StartupAndFfmpegTests
{
    [Fact]
    public void MediaCoreAvailabilityFollowsConfiguredLibraryPath()
    {
        using var temp = new TempDirectory("rewind-mediacore-availability");
        temp.EnsureCreated();
        string missingDll = temp.Combine("Rewind.MediaCore.dll");
        string? previous = Environment.GetEnvironmentVariable("REWIND_MEDIACORE_DLL");
        try
        {
            Environment.SetEnvironmentVariable("REWIND_MEDIACORE_DLL", missingDll);
            Assert.False(MediaCoreNative.IsAvailable());

            File.WriteAllText(missingDll, string.Empty);
            Assert.True(MediaCoreNative.IsAvailable());

            string defaultDll = Path.Combine(AppContext.BaseDirectory, "media", "Rewind.MediaCore.dll");
            Environment.SetEnvironmentVariable("REWIND_MEDIACORE_DLL", "relative/Rewind.MediaCore.dll");
            Assert.Equal(File.Exists(defaultDll), MediaCoreNative.IsAvailable());

            Environment.SetEnvironmentVariable("REWIND_MEDIACORE_DLL", "   ");
            Assert.Equal(File.Exists(defaultDll), MediaCoreNative.IsAvailable());
        }
        finally
        {
            Environment.SetEnvironmentVariable("REWIND_MEDIACORE_DLL", previous);
        }
    }

    [Fact]
    public void StartupRestoresRecordingStateAndAlwaysRecordOptionOverridesIt()
    {
        using var temp = new TempDirectory("rewind-startup");
        string startupPath = temp.Combine("startup.json");
        var startupFile = new StartupPreferencesFile(startupPath);

        Assert.False(startupFile.Load().ShouldStartRecording);

        startupFile.Save(new StartupPreferences(LastRecordingEnabled: true));
        Assert.True(startupFile.Load().ShouldStartRecording);

        startupFile.Save(new StartupPreferences(LastRecordingEnabled: false));
        Assert.False(startupFile.Load().ShouldStartRecording);

        startupFile.Save(new StartupPreferences(AlwaysStartRecording: true, LastRecordingEnabled: false));
        Assert.True(startupFile.Load().ShouldStartRecording);

        AppLaunchOptions launch = AppLaunchOptions.Parse(["--background"], @"D:\Programs\Rewind");
        Assert.True(launch.Background);
        Assert.Equal(@"D:\Programs\Rewind\Data", launch.DataDirectory);
        Assert.Equal(@"D:\Programs\Rewind\Data\live-clips.json", launch.Manifest);

        string dataDirectory = temp.Combine("Данные Rewind");
        string replayDirectory = temp.Combine("Мои повторы");
        File.WriteAllLines(temp.Combine("install-paths.txt"), [dataDirectory, replayDirectory], Encoding.Unicode);

        AppLaunchOptions installedLaunch = AppLaunchOptions.Parse([], temp.Path);
        Assert.Equal(dataDirectory, installedLaunch.DataDirectory);
        Assert.Equal(replayDirectory, installedLaunch.ReplayDirectory);
        Assert.Equal(Path.Combine(dataDirectory, "live-clips.json"), installedLaunch.Manifest);

        string manifestPath = temp.Combine("clips.json");
        AppLaunchOptions sectionedLaunch = AppLaunchOptions.Parse([manifestPath, dataDirectory, "screens", "--background"], temp.Path);
        Assert.Equal(manifestPath, sectionedLaunch.Manifest);
        Assert.Equal(dataDirectory, sectionedLaunch.DataDirectory);
        Assert.True(sectionedLaunch.Background);
        Assert.Equal("screens", sectionedLaunch.Section);

        Assert.Throws<ArgumentException>(() => AppLaunchOptions.Parse(["--resolve-install-ffmpeg", temp.Combine("a"), temp.Combine("b")], temp.Path));
        Assert.Throws<ArgumentException>(() => AppLaunchOptions.Parse(["--unknown-flag", dataDirectory], temp.Path));
        Assert.Throws<ArgumentException>(() => AppLaunchOptions.Parse([manifestPath, dataDirectory, "unknown-section"], temp.Path));
    }
}
