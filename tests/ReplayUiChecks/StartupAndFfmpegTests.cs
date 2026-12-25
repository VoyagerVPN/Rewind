using System.Text;
using Rewind.Preview;
using Xunit;

namespace ReplayUiChecks;

public sealed class StartupAndFfmpegTests
{
    [Fact]
    public async Task FfmpegSetupInstallsAndReusesSupportedPairs()
    {
        using var temp = new TempDirectory("rewind-ffmpeg");
        string app = temp.Combine("app");
        string tools = Path.Combine(app, "tools");
        string links = temp.Combine("Microsoft", "WinGet", "Links");
        Directory.CreateDirectory(tools);
        Directory.CreateDirectory(links);

        string bundledFfmpeg = Path.Combine(tools, "ffmpeg.exe");
        string invalidProbe = Path.Combine(tools, "ffprobe.exe");
        File.WriteAllText(bundledFfmpeg, "");
        File.WriteAllText(invalidProbe, "");
        Assert.Null(FfmpegTools.Find(app, temp.Path, null));

        string wingetFfmpeg = Path.Combine(links, "ffmpeg.exe");
        string wingetFfprobe = Path.Combine(links, "ffprobe.exe");
        File.WriteAllText(wingetFfprobe, "");
        var versions = new Dictionary<string, string>
        {
            [bundledFfmpeg] = "ffmpeg version 9.0.1-full_build-www.gyan.dev",
            [invalidProbe] = "ffprobe version 9.0.1-full_build-www.gyan.dev",
            [wingetFfprobe] = "ffprobe version 9.1-full_build-www.gyan.dev",
        };

        FfmpegTools? Find() => FfmpegTools.Find(app, temp.Path, null, versions.GetValueOrDefault);
        int installations = 0;
        async Task Install()
        {
            installations++;
            versions[wingetFfmpeg] = "ffmpeg version 9.1-full_build-www.gyan.dev";
            await File.WriteAllTextAsync(wingetFfmpeg, "");
        }

        Assert.Null(Find());
        Assert.True(await FfmpegTools.EnsureAsync(Find, Install));
        Assert.True(await FfmpegTools.EnsureAsync(Find, Install));
        Assert.Equal(1, installations);
        Assert.Equal(wingetFfmpeg, Find()?.Ffmpeg);

        versions[wingetFfprobe] = "ffprobe version 9.0.2-full_build-www.gyan.dev";
        Assert.False(await FfmpegTools.EnsureAsync(Find, () => Task.CompletedTask));

        versions[bundledFfmpeg] = "ffmpeg version 9.1.1-static";
        versions[invalidProbe] = "ffprobe version 9.1.1-static";
        Assert.Equal(bundledFfmpeg, Find()?.Ffmpeg);
        Assert.Equal(bundledFfmpeg, FfmpegTools.FindForInstallation(app, temp.Path, null, versions.GetValueOrDefault)?.Ffmpeg);

        versions[invalidProbe] = "ffprobe version 9.0.2-static";
        Assert.Null(FfmpegTools.FindForInstallation(app, temp.Path, null, versions.GetValueOrDefault));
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
    }
}
