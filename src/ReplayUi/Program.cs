using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.IO.Pipes;
using System.Text.Json;
using System.Windows;

namespace Rewind.Preview;

internal static class Program
{
    private static readonly JsonSerializerOptions ClipJsonOptions = new() { PropertyNameCaseInsensitive = true };
    private static int _crashCleanupDone;
    private static Exception? _lastLoggedCrash;

    [STAThread]
    private static void Main(string[] args)
    {
        if (args is ["--resolve-install-ffmpeg", string installationDirectory, string resultFile])
        {
            var pair = FfmpegTools.FindForInstallation(installationDirectory, FfmpegTools.LocalAppData, Environment.GetEnvironmentVariable("PATH"));
            File.WriteAllText(resultFile, JsonSerializer.Serialize(pair));
            return;
        }
        if (args is ["--setup", string installer, string defaultsFile])
        {
            Environment.ExitCode = SetupWindow.Run(installer, defaultsFile);
            return;
        }
        if (args is ["--video-worker", string pipeName, string parentPidText])
        {
            string? workerLanguage = Environment.GetEnvironmentVariable("REWIND_UI_LANGUAGE");
            if (workerLanguage is "en" or "ru") Localization.SetLanguage(workerLanguage);
            try { VideoWorker.RunAsync(pipeName, int.Parse(parentPidText, CultureInfo.InvariantCulture)).GetAwaiter().GetResult(); }
            catch { Environment.ExitCode = 1; }
            return;
        }
        if (args is ["--media-worker", string mediaPipeName, string mediaParentPidText])
        {
            string? workerLanguage = Environment.GetEnvironmentVariable("REWIND_UI_LANGUAGE");
            if (workerLanguage is "en" or "ru") Localization.SetLanguage(workerLanguage);
            try { MediaWorker.RunAsync(mediaPipeName, int.Parse(mediaParentPidText, CultureInfo.InvariantCulture)).GetAwaiter().GetResult(); }
            catch { Environment.ExitCode = 1; }
            return;
        }
        if (args is ["--audio-anchor"])
        {
            Console.In.ReadLine();
            return;
        }

        AppLaunchOptions launch;
        try
        {
            launch = AppLaunchOptions.Parse(args, AppContext.BaseDirectory);
        }
        catch (ArgumentException error)
        {
            Trace.TraceError("Invalid Rewind launch arguments: {0}", error.Message);
            Environment.ExitCode = 2;
            return;
        }

        string manifest = launch.Manifest;
        string diagnostics = launch.DataDirectory;
        Directory.CreateDirectory(diagnostics);
        if (!File.Exists(manifest)) File.WriteAllText(manifest, "[]");
        string instanceId = AppLaunchOptions.InstanceId(diagnostics);
        string instanceName = "Local\\Rewind-" + instanceId;
        using var instance = new Mutex(true, instanceName, out bool firstInstance);
        if (!firstInstance)
        {
            if (!launch.Background && !TryNotifyRunningInstance(instanceId, launch.Section))
                Native.PostMessage(0xffff, Native.RegisterWindowMessage("Rewind.Show." + instanceId), 0, 0);
            return;
        }

        OverlayWindow? activeWindow = null;

        void HandleFatalCrash(string source, Exception? error)
        {
            WriteCrashLog(diagnostics, source, error);
            if (Interlocked.Exchange(ref _crashCleanupDone, 1) == 0)
            {
                try { activeWindow?.EmergencyCleanupForCrash(); }
                catch { }
            }
        }

        AppDomain.CurrentDomain.UnhandledException += (_, eventArgs) =>
            HandleFatalCrash(
                "AppDomain.UnhandledException",
                eventArgs.ExceptionObject as Exception ?? new InvalidOperationException(eventArgs.ExceptionObject?.ToString() ?? "Unknown unhandled exception."));

        TaskScheduler.UnobservedTaskException += (_, eventArgs) =>
        {
            WriteCrashLog(diagnostics, "TaskScheduler.UnobservedTaskException", eventArgs.Exception);
            eventArgs.SetObserved();
        };

        Clip[] clips = JsonSerializer.Deserialize<Clip[]>(File.ReadAllText(manifest), ClipJsonOptions)
            ?? throw new InvalidDataException("No clips.");
        var app = new Application { ShutdownMode = ShutdownMode.OnMainWindowClose };
        SynchronizationContext.SetSynchronizationContext(new System.Windows.Threading.DispatcherSynchronizationContext(app.Dispatcher));
        RewindThemeHelper.EnsureLoaded(app);
        app.DispatcherUnhandledException += (_, eventArgs) =>
            HandleFatalCrash("DispatcherUnhandledException", eventArgs.Exception);

        var mainWindow = new OverlayWindow(clips, diagnostics, launch.ReplayDirectory);
        activeWindow = mainWindow;
        app.MainWindow = mainWindow;
        app.SessionEnding += (_, _) => mainWindow.HandleSessionEnding();
        mainWindow.StartSingleInstanceIpc(instanceId);
        if (launch.Section is string section) mainWindow.ShowSettingsSection(section);
        app.Startup += async (_, _) =>
        {
            _ = new System.Windows.Interop.WindowInteropHelper(mainWindow).EnsureHandle();
            if (!launch.Background) mainWindow.ShowOverlay();
            await mainWindow.RestoreStartupRecordingAsync();
        };
        app.Run();
    }

    internal static string SingleInstancePipeName(string instanceId) => "Rewind-ipc-" + instanceId;

    private static bool TryNotifyRunningInstance(string instanceId, string? section)
    {
        string pipeName = SingleInstancePipeName(instanceId);
        byte[] payload = JsonSerializer.SerializeToUtf8Bytes(new SingleInstanceCommand(true, section));
        const int totalTimeoutMs = 1500;
        var deadline = Stopwatch.StartNew();
        while (true)
        {
            int remainingMs = totalTimeoutMs - (int)deadline.ElapsedMilliseconds;
            if (remainingMs <= 0) return false;
            try
            {
                using var client = new NamedPipeClientStream(".", pipeName, PipeDirection.Out, PipeOptions.CurrentUserOnly);
                client.Connect(Math.Min(remainingMs, 150));
                client.Write(payload, 0, payload.Length);
                client.Flush();
                return true;
            }
            catch (UnauthorizedAccessException)
            {
                return false;
            }
            catch (Exception error) when (error is TimeoutException or IOException)
            {
                // Первый экземпляр ещё может завершать инициализацию или обрабатывать предыдущий вызов.
                int waitMs = Math.Min(50, totalTimeoutMs - (int)deadline.ElapsedMilliseconds);
                if (waitMs <= 0) return false;
                Thread.Sleep(waitMs);
            }
        }
    }

    private static void WriteCrashLog(string diagnostics, string source, Exception? error)
    {
        if (error is not null && ReferenceEquals(Interlocked.Exchange(ref _lastLoggedCrash, error), error))
            return;
        try
        {
            Directory.CreateDirectory(diagnostics);
            string stamp = DateTime.UtcNow.ToString("yyyyMMdd-HHmmss-fff", CultureInfo.InvariantCulture);
            string path = Path.Combine(diagnostics, $"crash-{stamp}.log");
            string report = $"UTC: {DateTime.UtcNow:O}{Environment.NewLine}" +
                            $"Version: {AppVersion.InformationalVersion}{Environment.NewLine}" +
                            $"Source: {source}{Environment.NewLine}" +
                            $"Exception: {error}{Environment.NewLine}";
            File.AppendAllText(path, report);
        }
        catch
        {
        }
    }
}

internal sealed record SingleInstanceCommand(bool Show, string? Section);

public sealed record Clip(string Title, string Subtitle, string Video, string Thumbnail,
    string?[] Audio, double Duration, double Fps, bool EmbeddedSystemAudio = false, string[]? EmbeddedAudioSources = null,
    string? MonitorName = null, string? EventId = null, Clip[]? Screens = null,
    string? ApplicationName = null, string? SessionId = null, DateTime? SessionStartedUtc = null, DateTime? SavedAtUtc = null);
