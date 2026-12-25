using System.Diagnostics;
using System.IO;
using System.IO.Pipes;
using System.Runtime.InteropServices;
using System.Text.Json;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Interop;
using System.Windows.Threading;
using Rewind.Preview;

internal static class Program
{
    private static readonly double[] OverlayRegionScales = [1d, 1.25];
    private static readonly string[] VerifiedOverlayRegionChecks =
        ["sidebar-visible", "player-visible", "top-bottom-gaps", "side-gaps", "100-and-125-percent-dpi", "reset-after-player-close"];
    private static readonly (string Culture, string Expected)[] SystemDefaultLanguageCases =
        [("ru-RU", "ru"), ("en-GB", "en"), ("ja-JP", "en")];

    [STAThread]
    private static void Main(string[] args)
    {
        if (args.Length > 0 && args[0] == "/S") return;
        if (args is ["--default-language", string culture, string expected])
        {
            System.Globalization.CultureInfo.CurrentUICulture = System.Globalization.CultureInfo.GetCultureInfo(culture);
            string absent = Path.Combine(Path.GetTempPath(), "rewind-absent-" + Guid.NewGuid().ToString("N"), "language.json");
            if (new LanguagePreferencesFile(absent).Load() != expected) throw new InvalidOperationException("Incorrect system-language default for " + culture);
            return;
        }
        if (args is ["--validate", string validateDirectory])
        {
            RunCaptureValidation(validateDirectory);
            return;
        }
        if (args is ["--media-worker-errors"])
        {
            CheckMediaWorkerMissingFileErrorKinds();
            return;
        }
        var app = new Application { ShutdownMode = ShutdownMode.OnExplicitShutdown };
        RewindThemeHelper.EnsureLoaded(app);
        SynchronizationContext.SetSynchronizationContext(new DispatcherSynchronizationContext(app.Dispatcher));
        ushort systemLanguage = GetUserDefaultUILanguage();
        string directory = Path.Combine(Path.GetTempPath(), "rewind-language-ui-" + Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(directory);
        try
        {
            new LanguagePreferencesFile(Path.Combine(directory, "language.json")).Save("ru");
            var shortcut = new HotkeyChord(7, 0x78);
            new HotkeySettingsFile(Path.Combine(directory, "hotkeys.json")).Save(new HotkeySettings(null, shortcut, null)
                { CaptureToggle = null, Settings = null, Player = new PlayerHotkeySettings(null, null, null, null, null) { GoToStart = null, Delete = null } });
            Environment.SetEnvironmentVariable("REWIND_TEST_NO_ACTIVATE", "1");
            var panel = new OverlayWindow([], directory);
            const int conflictId = 1;
            if (!RegisterHotKey(0, conflictId, shortcut.Modifiers, shortcut.Key))
                throw new InvalidOperationException("Could not reserve the test shortcut.");
            using var shortcutWindow = new HwndSource(new HwndSourceParameters("Rewind shortcut check"));
            try
            {
                panel.RegisterHotkeys(shortcutWindow.Handle);
            }
            finally { _ = UnregisterHotKey(0, conflictId); }
            var shortcutStatus = (TextBlock)panel.FindName("SaveHotkeyStatus");
            if (shortcutStatus.Text != "Сочетание уже зарегистрировано в Windows (1409). Выбери другое или повтори попытку.")
                throw new InvalidOperationException("A Windows shortcut conflict must initially be shown in Russian.");
            var status = (TextBlock)panel.FindName("CaptureStatusText");
            var language = (ComboBox)panel.FindName("InterfaceLanguagePicker");
            var grouping = (ComboBox)panel.FindName("RecentGroupingPicker");
            grouping.SelectedIndex = 2;
            panel.ShowSettingsSection("replay");
            if (status.Text != "Запись выключена" || language.SelectedIndex != 1)
                throw new InvalidOperationException("The saved Russian language must be applied on launch.");
            if (GetThreadUILanguage() != 0x0419) throw new InvalidOperationException("Russian must be preferred for native dialogs on the app's UI thread.");
            using (new FileStream(Path.Combine(directory, "language.json"), FileMode.Open, FileAccess.Read, FileShare.None))
            {
                language.SelectedIndex = 0;
                if (language.SelectedIndex != 1 || ((TextBlock)panel.FindName("SettingsMessageText")).Text is not string message ||
                    !message.StartsWith("Не удалось сохранить язык:", StringComparison.Ordinal))
                    throw new InvalidOperationException("A failed save must keep the selected language and report the error.");
            }
            nint foreground = GetForegroundWindow();
            panel.ShowLocalizedActionToast("language-test", "Message.SavingReplay",
                () => Rewind.Preview.Localization.Text("Message.PreparingVideo"),
                Wpf.Ui.Controls.SymbolRegular.Save24, persistent: true);
            Window toast = app.Windows.OfType<Window>().Single(window => window.FindName("ToastTitle") is TextBlock title && title.Text == "Сохранение повтора…");
            if (GetForegroundWindow() != foreground) throw new InvalidOperationException("A notification must not activate another window.");
            language.SelectedIndex = 0;
            if (status.Text != "Recording is off" || (string)app.FindResource("Settings.Language") != "Language" ||
                ((TextBlock)panel.FindName("SettingsLabel")).Text != "Back" || grouping.SelectedIndex != 2 ||
                grouping.Items[2].ToString() != "By session")
                throw new InvalidOperationException("Changing the language must immediately update both dynamic and static interface text.");
            if (shortcutStatus.Text != "This shortcut is already registered in Windows (1409). Choose another or try again.")
                throw new InvalidOperationException("An existing Windows shortcut conflict must switch to English.");
            if (((TextBlock)toast.FindName("ToastTitle")).Text != "Saving replay…" ||
                ((TextBlock)toast.FindName("ToastDetail")).Text != "Preparing video")
                throw new InvalidOperationException("An existing notification must change language without being dismissed.");
            if (GetThreadUILanguage() != 0x0409 || GetUserDefaultUILanguage() != systemLanguage)
                throw new InvalidOperationException("Switching the app language must set the UI thread preference without changing the Windows language.");
            panel.Close();
            var restarted = new OverlayWindow([], directory);
            try
            {
                if (((ComboBox)restarted.FindName("InterfaceLanguagePicker")).SelectedIndex != 0 ||
                    ((TextBlock)restarted.FindName("CaptureStatusText")).Text != "Recording is off")
                    throw new InvalidOperationException("The selected English language must survive an application restart.");
            }
            finally { restarted.Close(); }
            Console.WriteLine("PASS language_changes_live_and_survives_restart");
            CheckSetupLanguage(directory, preserveExisting: false);
            CheckSetupLanguage(directory, preserveExisting: true);
            CheckSystemDefaults();
            CheckCaptureValidation(directory, "en");
            CheckCaptureValidation(directory, "ru");
            CheckVideoWorkerLanguage("en", null, "The video player could not complete the action");
            CheckVideoWorkerLanguage("ru", null, "Видеоплеер не смог завершить действие");
            CheckVideoWorkerLanguage("en", "ru", "Видеоплеер не смог завершить действие");
            CheckVideoWorkerLanguage("ru", "en", "The video player could not complete the action");
            CheckMediaWorkerMissingFileErrorKinds();
        }
        finally { app.Shutdown(); Directory.Delete(directory, true); }
    }

    private static void RunCaptureValidation(string folder)
    {
        var validationApp = new Application { ShutdownMode = ShutdownMode.OnExplicitShutdown };
        RewindThemeHelper.EnsureLoaded(validationApp);
        validationApp.Startup += async (_, _) =>
        {
            try
            {
                using var telemetry = new UiTelemetry(validationApp.Dispatcher, folder, () => false);
                var player = new ReplayPlayerView(telemetry, folder);
                await player.ClosePlayerAsync();
                var panel = new OverlayWindow([], folder);
                try { CheckCaptureIndicator(panel); }
                finally { panel.Close(); }
                CheckOverlayRegion(folder);
                File.Delete(Path.Combine(folder, "error.txt"));
            }
            catch (Exception error)
            {
                File.WriteAllText(Path.Combine(folder, "error.txt"), error.ToString());
                Environment.ExitCode = 1;
            }
            finally { validationApp.Shutdown(); }
        };
        validationApp.Run();
    }

    private static void CheckCaptureIndicator(OverlayWindow panel)
    {
        if (panel.HeaderCaptureErrorDot.Visibility != Visibility.Collapsed)
            throw new InvalidOperationException("Capture error indicator must be hidden when the panel opens.");
        var color = System.Windows.Media.Colors.Gray;
        var recording = new ReplayStatus(true, 8, 8, 1, 240, 0, 0, null);
        var recovering = recording with { Recovering = true };
        panel.RenderCaptureIndicator(recovering, true, color);
        if (panel.HeaderCaptureErrorDot.Visibility != Visibility.Visible || panel.HeaderCaptureErrorDot.Opacity != 1 ||
            panel.CaptureStatusText.Text != Rewind.Preview.Localization.Text("Message.RecordingInterruptedRecovering"))
            throw new InvalidOperationException("While recovering, the panel must show capture interruption instead of an audio warning.");
        panel.RenderCaptureIndicator(recovering, true, color, advanceBlink: true);
        if (panel.HeaderCaptureErrorDot.Opacity != 0)
            throw new InvalidOperationException("Capture error indicator must blink off on the next tick.");
        panel.RenderCaptureIndicator(recording with { Running = false, Error = "Video capture failure" }, false, color);
        panel.RenderCaptureIndicator(null, false, color, advanceBlink: true);
        if (panel.HeaderCaptureErrorDot.Opacity != 1 || panel.CaptureStatusText.Text != Rewind.Preview.Localization.Text("Message.RecordingInterrupted") ||
            panel.CaptureFailureText.Text != "Video capture failure")
            throw new InvalidOperationException("An interrupted session must retain the indicator and failure reason.");
        panel.RenderCaptureIndicator(recording, false, color);
        if (panel.HeaderCaptureErrorDot.Visibility != Visibility.Collapsed || panel.CaptureFailureText.Visibility != Visibility.Collapsed ||
            panel.CaptureStatusText.Text != Rewind.Preview.Localization.Text("Message.Recording9d0a624f"))
            throw new InvalidOperationException("Resumed recording must clear the error indicator and failure message.");
    }

    private static void CheckOverlayRegion(string folder)
    {
        var window = new Window { WindowStyle = WindowStyle.None, ShowInTaskbar = false, ShowActivated = false };
        nint handle = new WindowInteropHelper(window).EnsureHandle();
        nint region = CreateRectRgn(0, 0, 0, 0);
        try
        {
            foreach (double scale in OverlayRegionScales)
            {
                PanelBounds sidebar = PanelGeometry.ForMonitor(0, 0, 2560, 1440, scale, false);
                PanelBounds player = PanelGeometry.PlayerSurfaceBounds(2560, 1440, scale);
                OverlayWindowRegion.Apply(handle, sidebar.Width, 1440, player);
                if (GetWindowRgn(handle, region) != 3 ||
                    !PtInRegion(region, sidebar.Width / 2, 720) || !PtInRegion(region, player.Left + player.Width / 2, 720) ||
                    PtInRegion(region, 1600, 10) || PtInRegion(region, 1600, 1430) ||
                    PtInRegion(region, sidebar.Width + 2, 720) || PtInRegion(region, 2559, 720))
                    throw new InvalidOperationException("Window region must keep sidebar and player visible while leaving gaps transparent.");
            }
            OverlayWindowRegion.Apply(handle, 520, 1440, null);
            if (GetWindowRgn(handle, region) != 0 || IsWindowVisible(handle))
                throw new InvalidOperationException("Compact mode must reset the window region without showing the test window.");
            File.WriteAllText(Path.Combine(folder, "region.json"), JsonSerializer.Serialize(new
            {
                verified = VerifiedOverlayRegionChecks,
                shown = false,
            }));
        }
        finally { _ = DeleteObject(region); window.Close(); }
    }

    private static void CheckCaptureValidation(string root, string language)
    {
        string directory = Path.Combine(root, "validate-" + language);
        Directory.CreateDirectory(directory);
        new LanguagePreferencesFile(Path.Combine(directory, "language.json")).Save(language);
        var start = new ProcessStartInfo(Environment.ProcessPath!)
        { UseShellExecute = false, CreateNoWindow = true };
        start.ArgumentList.Add("--validate"); start.ArgumentList.Add(directory);
        using Process child = Process.Start(start) ?? throw new InvalidOperationException("Could not start capture validation.");
        if (!child.WaitForExit(15000)) { child.Kill(entireProcessTree: true); throw new TimeoutException("Capture validation timed out."); }
        if (child.ExitCode != 0)
        {
            string errorPath = Path.Combine(directory, "error.txt");
            string detail = File.Exists(errorPath) ? File.ReadAllText(errorPath) : $"Exit code: {child.ExitCode}";
            throw new InvalidOperationException($"Capture validation failed in {language}: {detail}");
        }
        Console.WriteLine("PASS capture_validation_" + language);
    }

    private static void CheckSystemDefaults()
    {
        foreach (var (culture, expected) in SystemDefaultLanguageCases)
        {
            var start = new ProcessStartInfo(Environment.ProcessPath!) { UseShellExecute = false, CreateNoWindow = true, RedirectStandardOutput = true, RedirectStandardError = true };
            start.ArgumentList.Add("--default-language"); start.ArgumentList.Add(culture); start.ArgumentList.Add(expected);
            using Process child = Process.Start(start) ?? throw new InvalidOperationException("Could not start the system-language check.");
            if (!child.WaitForExit(15000)) { child.Kill(entireProcessTree: true); throw new TimeoutException("System-language check timed out."); }
            if (child.ExitCode != 0) throw new InvalidOperationException(child.StandardError.ReadToEnd());
        }
        Console.WriteLine("PASS supported_system_languages_and_english_fallback");
    }

    [DllImport("kernel32.dll")] private static extern ushort GetThreadUILanguage();
    [DllImport("kernel32.dll")] private static extern ushort GetUserDefaultUILanguage();
    [DllImport("user32.dll")] [return: MarshalAs(UnmanagedType.Bool)] private static extern bool RegisterHotKey(nint window, int id, uint modifiers, uint key);
    [DllImport("user32.dll")] [return: MarshalAs(UnmanagedType.Bool)] private static extern bool UnregisterHotKey(nint window, int id);
    [DllImport("user32.dll")] private static extern nint GetForegroundWindow();
    [DllImport("user32.dll", EntryPoint = "GetWindowLongPtrW")] private static extern nint GetWindowLongPtr(nint handle, int index);
    [DllImport("gdi32.dll")] private static extern nint CreateRectRgn(int left, int top, int right, int bottom);
    [DllImport("gdi32.dll")] [return: MarshalAs(UnmanagedType.Bool)] private static extern bool PtInRegion(nint region, int x, int y);
    [DllImport("gdi32.dll")] [return: MarshalAs(UnmanagedType.Bool)] private static extern bool DeleteObject(nint region);
    [DllImport("user32.dll")] private static extern int GetWindowRgn(nint window, nint region);
    [DllImport("user32.dll")] [return: MarshalAs(UnmanagedType.Bool)] private static extern bool IsWindowVisible(nint window);

    private static void CheckSetupLanguage(string root, bool preserveExisting)
    {
        string fixture = Path.Combine(root, preserveExisting ? "update" : "first-install");
        string install = Path.Combine(fixture, "program"), data = Path.Combine(fixture, "data"), replays = Path.Combine(fixture, "replays");
        if (FfmpegTools.Find(install) is null)
            throw new InvalidOperationException($"Setup checks require FFmpeg and FFprobe {FfmpegTools.MinimumVersion} or later via WinGet or PATH.");
        Directory.CreateDirectory(fixture);
        if (preserveExisting) new LanguagePreferencesFile(Path.Combine(data, "language.json")).Save("ru");
        string defaults = Path.Combine(fixture, "defaults.txt");
        File.WriteAllLines(defaults, [install, data, replays]);
        string? previousNoActivate = Environment.GetEnvironmentVariable("REWIND_TEST_NO_ACTIVATE");
        Environment.SetEnvironmentVariable("REWIND_TEST_NO_ACTIVATE", "1");
        var window = new SetupWindow(Environment.ProcessPath!, defaults);
        try
        {
            if (window.ShowActivated) throw new InvalidOperationException("Setup inspection must not change the foreground window.");
            nint handle = new WindowInteropHelper(window).EnsureHandle();
            if ((GetWindowLongPtr(handle, -20).ToInt64() & 0x08000000) == 0)
                throw new InvalidOperationException("A setup inspection window must be protected against activation.");
            var selector = (ComboBox)window.FindName("LanguagePicker");
            var installButton = (Button)window.FindName("InstallButton");
            var dataInput = (TextBox)window.FindName("DataDirectory");
            var status = (TextBlock)window.FindName("Status");
            selector.SelectedIndex = 0;
            dataInput.Text = "invalid";
            installButton.RaiseEvent(new RoutedEventArgs(Button.ClickEvent));
            if (status.Text != "Choose three different folders on local drives.") throw new InvalidOperationException("Setup validation must use the selected language.");
            selector.SelectedIndex = 1;
            if (status.Text != "Укажите три разные папки на локальных дисках.") throw new InvalidOperationException("An existing setup error must change language immediately.");
            dataInput.Text = data;
            selector.SelectedIndex = 0;
            installButton.RaiseEvent(new RoutedEventArgs(Button.ClickEvent));
            var frame = new DispatcherFrame();
            var watch = Stopwatch.StartNew();
            var timer = new DispatcherTimer { Interval = TimeSpan.FromMilliseconds(20) };
            timer.Tick += (_, _) =>
            {
                if (((FrameworkElement)window.FindName("Complete")).Visibility == Visibility.Visible || watch.Elapsed > TimeSpan.FromSeconds(15))
                { timer.Stop(); frame.Continue = false; }
            };
            timer.Start(); Dispatcher.PushFrame(frame);
            if (((FrameworkElement)window.FindName("Complete")).Visibility != Visibility.Visible)
                throw new InvalidOperationException("Setup did not complete: " + ((TextBlock)window.FindName("Status")).Text);
            string actual = new LanguagePreferencesFile(Path.Combine(data, "language.json")).Load("fr-FR");
            if (actual != (preserveExisting ? "ru" : "en"))
                throw new InvalidOperationException("Setup must pass the first-install choice and preserve a previous explicit choice on update.");
        }
        finally { window.Close(); Environment.SetEnvironmentVariable("REWIND_TEST_NO_ACTIVATE", previousNoActivate); }
        Console.WriteLine(preserveExisting ? "PASS setup_preserves_existing_language" : "PASS setup_passes_selected_language_to_app");
    }

    private static void CheckVideoWorkerLanguage(string initial, string? changed, string expected)
    {
        string name = "rewind-language-check-" + Guid.NewGuid().ToString("N");
        using var pipe = new NamedPipeServerStream(name, PipeDirection.InOut, 1, PipeTransmissionMode.Byte, PipeOptions.Asynchronous | PipeOptions.CurrentUserOnly);
        var start = new ProcessStartInfo(Path.Combine(AppContext.BaseDirectory, "Rewind.exe"))
        { UseShellExecute = false, CreateNoWindow = true, RedirectStandardOutput = true, RedirectStandardError = true };
        start.ArgumentList.Add("--video-worker"); start.ArgumentList.Add(name); start.ArgumentList.Add(Environment.ProcessId.ToString());
        start.Environment["REWIND_UI_LANGUAGE"] = initial;
        using Process worker = Process.Start(start) ?? throw new InvalidOperationException("Could not start the test video worker.");
        using var timeout = new CancellationTokenSource(TimeSpan.FromSeconds(15));
        try
        {
            pipe.WaitForConnectionAsync(timeout.Token).GetAwaiter().GetResult();
            using var reader = new StreamReader(pipe, leaveOpen: true);
            using var writer = new StreamWriter(pipe, leaveOpen: true) { AutoFlush = true };
            if (changed is not null) writer.WriteLine(JsonSerializer.Serialize(new { Kind = "language", Language = changed }));
            writer.WriteLine("{\"Kind\":\"open\",\"Handle\":0,\"Headless\":false}");
            string line = reader.ReadLineAsync(timeout.Token).AsTask().GetAwaiter().GetResult() ?? throw new InvalidOperationException("Video worker closed without an error response.");
            using JsonDocument message = JsonDocument.Parse(line);
            string? error = message.RootElement.GetProperty("Error").GetString();
            if (error is null || !error.StartsWith(expected, StringComparison.Ordinal))
                throw new InvalidOperationException("The video worker must apply a language change before reporting the next error: " + error);
            Console.WriteLine("PASS video_worker_applies_language_changes_before_errors");
        }
        finally { if (!worker.HasExited) { worker.Kill(entireProcessTree: true); worker.WaitForExit(); } }
    }

    private static void CheckMediaWorkerMissingFileErrorKinds()
    {
        string tempDirectory = Path.Combine(Path.GetTempPath(), "rewind-media-worker-errors-" + Guid.NewGuid().ToString("N"));
        string unicodeDirectory = Path.Combine(tempDirectory, "нет-файла");
        Directory.CreateDirectory(tempDirectory);
        string missingPath = Path.Combine(tempDirectory, "nope.mp4");
        string unicodeMissingPath = Path.Combine(unicodeDirectory, "клип.mp4");
        string corruptPath = Path.Combine(tempDirectory, "corrupt.mp4");
        File.WriteAllText(corruptPath, "not a valid media container");

        string controlPipeName = "rewind-media-check-" + Guid.NewGuid().ToString("N");
        string pcmPipeName = "rewind-media-pcm-check-" + Guid.NewGuid().ToString("N");
        using var controlPipe = new NamedPipeServerStream(controlPipeName, PipeDirection.InOut, 1, PipeTransmissionMode.Byte, PipeOptions.Asynchronous | PipeOptions.CurrentUserOnly);
        using var pcmPipe = new NamedPipeServerStream(pcmPipeName, PipeDirection.In, 1, PipeTransmissionMode.Byte, PipeOptions.Asynchronous | PipeOptions.CurrentUserOnly);
        Task pcmConnect = pcmPipe.WaitForConnectionAsync();
        _ = pcmConnect.ContinueWith(static task => _ = task.Exception, CancellationToken.None, TaskContinuationOptions.OnlyOnFaulted | TaskContinuationOptions.ExecuteSynchronously, TaskScheduler.Default);

        var start = new ProcessStartInfo(Path.Combine(AppContext.BaseDirectory, "Rewind.exe"))
        { UseShellExecute = false, CreateNoWindow = true, RedirectStandardOutput = true, RedirectStandardError = true };
        start.ArgumentList.Add("--media-worker");
        start.ArgumentList.Add(controlPipeName);
        start.ArgumentList.Add(Environment.ProcessId.ToString(System.Globalization.CultureInfo.InvariantCulture));
        start.Environment["REWIND_UI_LANGUAGE"] = "en";
        using Process worker = Process.Start(start) ?? throw new InvalidOperationException("Could not start the test media worker.");
        using var timeout = new CancellationTokenSource(TimeSpan.FromSeconds(15));
        try
        {
            controlPipe.WaitForConnectionAsync(timeout.Token).GetAwaiter().GetResult();
            using var reader = new StreamReader(controlPipe, leaveOpen: true);
            using var writer = new StreamWriter(controlPipe, leaveOpen: true) { AutoFlush = true };

            string SendAndAssertError(object command, string expectedKind, out string errorMessage)
            {
                writer.WriteLine(JsonSerializer.Serialize(command));
                string line = reader.ReadLineAsync(timeout.Token).AsTask().GetAwaiter().GetResult()
                    ?? throw new InvalidOperationException("Media worker closed without a response.");
                using JsonDocument response = JsonDocument.Parse(line);
                JsonElement root = response.RootElement;
                if (root.GetProperty("Ok").GetBoolean())
                    throw new InvalidOperationException("Expected media worker error response: " + line);
                string actualKind = root.GetProperty("ErrorKind").GetString() ?? string.Empty;
                if (!string.Equals(actualKind, expectedKind, StringComparison.Ordinal))
                    throw new InvalidOperationException($"Expected ErrorKind '{expectedKind}', got '{actualKind}': {line}");
                errorMessage = root.GetProperty("Error").GetString() ?? string.Empty;
                if (string.IsNullOrWhiteSpace(errorMessage))
                    throw new InvalidOperationException("Media worker error message must not be empty: " + line);
                return line;
            }

            SendAndAssertError(new { Id = 1, Kind = "probe", File = missingPath, PositionSeconds = 0.0, WindowSeconds = 0.5 }, "not-found", out string probeError);
            SendAndAssertError(new { Id = 2, Kind = "find-next", File = missingPath, PositionSeconds = 0.0, DurationSeconds = 10.0, WindowSeconds = 0.5 }, "not-found", out string findNextError);
            SendAndAssertError(new { Id = 3, Kind = "inspect", File = missingPath }, "not-found", out string inspectError);
            SendAndAssertError(new { Id = 4, Kind = "inspect", File = unicodeMissingPath }, "not-found", out string unicodeInspectError);
            SendAndAssertError(new { Id = 5, Kind = "inspect", File = tempDirectory }, "not-found", out string directoryInspectError);
            SendAndAssertError(
                new
                {
                    Id = 6,
                    Kind = "audio-open",
                    PcmPipeName = "rewind-unused-pipe-" + Guid.NewGuid().ToString("N"),
                    PositionSeconds = 0.0,
                    AudioSlots = new object[]
                    {
                        new { File = missingPath, StreamOrdinal = 0 },
                        new { File = (string?)null, StreamOrdinal = 0 },
                        new { File = (string?)null, StreamOrdinal = 0 },
                    },
                },
                "not-found",
                out string audioSlot0Error);
            SendAndAssertError(
                new
                {
                    Id = 7,
                    Kind = "audio-open",
                    PcmPipeName = pcmPipeName,
                    PositionSeconds = 0.0,
                    AudioSlots = new object[]
                    {
                        new { File = (string?)null, StreamOrdinal = 0 },
                        new { File = "", StreamOrdinal = 0 },
                        new { File = unicodeMissingPath, StreamOrdinal = 0 },
                    },
                },
                "not-found",
                out string audioSlot2Error);

            string[] missingErrors = [probeError, findNextError, inspectError, unicodeInspectError, directoryInspectError, audioSlot0Error, audioSlot2Error];
            if (missingErrors.Any(message => !string.Equals(message, probeError, StringComparison.Ordinal)))
                throw new InvalidOperationException("Media worker missing-file error messages diverged: " + string.Join(" | ", missingErrors));

            // Existing corrupt media files must still report invalid-data rather than not-found.
            SendAndAssertError(new { Id = 8, Kind = "inspect", File = corruptPath }, "invalid-data", out _);
            SendAndAssertError(new { Id = 9, Kind = "probe", File = corruptPath, PositionSeconds = 0.0, WindowSeconds = 0.5 }, "invalid-data", out _);
            SendAndAssertError(
                new
                {
                    Id = 10,
                    Kind = "audio-open",
                    PcmPipeName = pcmPipeName,
                    PositionSeconds = 0.0,
                    AudioSlots = new object[]
                    {
                        new { File = corruptPath, StreamOrdinal = 0 },
                        new { File = (string?)null, StreamOrdinal = 0 },
                        new { File = (string?)null, StreamOrdinal = 0 },
                    },
                },
                "invalid-data",
                out _);

            writer.WriteLine(JsonSerializer.Serialize(new { Id = 11, Kind = "close" }));
            string closeLine = reader.ReadLineAsync(timeout.Token).AsTask().GetAwaiter().GetResult()
                ?? throw new InvalidOperationException("Media worker closed without responding to close.");
            using JsonDocument closeResponse = JsonDocument.Parse(closeLine);
            if (!closeResponse.RootElement.GetProperty("Ok").GetBoolean())
                throw new InvalidOperationException("Media worker close command failed: " + closeLine);
            Console.WriteLine("PASS media_worker_missing_file_error_kinds");
        }
        finally
        {
            if (!worker.HasExited) { worker.Kill(entireProcessTree: true); worker.WaitForExit(); }
            try { Directory.Delete(tempDirectory, recursive: true); } catch (IOException) { }
        }
    }
}
