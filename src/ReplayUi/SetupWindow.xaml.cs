using System.ComponentModel;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Runtime.InteropServices;
using System.Security;
using System.Text;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Input;
using Microsoft.Win32;
using Microsoft.Win32.SafeHandles;

namespace Rewind.Preview;

public partial class SetupWindow : Window
{
    private const string UninstallRegistrySubKey = @"Software\Microsoft\Windows\CurrentVersion\Uninstall\Rewind";
    private const uint ProcessQueryLimitedInformation = 0x1000;

    private readonly string _installer;
    private readonly string _optionsFile;
    private readonly string? _existingInstallDirectory;
    private bool _installing;
    private int _result = 1;
    private Func<string>? _statusText;

    private sealed class SetupFailure(string key, params object?[] arguments) : InvalidOperationException
    {
        public override string Message => Localization.Format(key, arguments);
        public Func<string> CreateLocalizedText() => () => Localization.Format(key, arguments);
    }

    internal SetupWindow(string installer, string defaultsFile)
    {
        _installer = installer;
        _optionsFile = Path.Combine(Path.GetDirectoryName(Path.GetFullPath(defaultsFile))!, "setup-options.txt");
        RewindThemeHelper.EnsureLoaded(Application.Current);
        string language = CultureInfo.CurrentUICulture.TwoLetterISOLanguageName == "ru" ? "ru" : "en";
        UiLanguage.Apply(language);
        InitializeComponent();
        // Сквозная проверка открывает настоящее окно, не меняя активное приложение.
        TestWindowActivation.Configure(this);
        SetupVersion.Text = typeof(AppVersion).Assembly.GetName().Version?.ToString(3);
        SetupVersion.ToolTip = AppVersion.InformationalVersion;

        string localAppData = Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData);
        string fallbackInstall = Path.Combine(localAppData, "Programs", "Rewind");
        string fallbackData = Path.Combine(localAppData, "Rewind", "Data");
        string videosFolder = Environment.GetFolderPath(Environment.SpecialFolder.MyVideos);
        if (string.IsNullOrWhiteSpace(videosFolder))
            videosFolder = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), "Videos");
        string fallbackReplays = Path.Combine(videosFolder, "Rewind");

        string[] defaults = File.ReadAllLines(defaultsFile);
        string defaultInstall = defaults.Length >= 3 && !string.IsNullOrWhiteSpace(defaults[0]) ? defaults[0].Trim() : fallbackInstall;
        string defaultData = defaults.Length >= 3 && !string.IsNullOrWhiteSpace(defaults[1]) ? defaults[1].Trim() : fallbackData;
        string defaultReplays = defaults.Length >= 3 && !string.IsNullOrWhiteSpace(defaults[2]) ? defaults[2].Trim() : fallbackReplays;

        bool testIsolation = Environment.GetEnvironmentVariable("REWIND_TEST_NO_ACTIVATE") == "1";
        if (!testIsolation && TryReadExistingInstallation(out string existingInstall, out string? existingData, out string? existingReplays))
        {
            _existingInstallDirectory = existingInstall;
            string standardDefault = fallbackInstall;
            bool usesStandardOrSameDefault =
                (TryNormalizePath(defaultInstall, out string normalizedDefault) &&
                 (string.Equals(normalizedDefault, existingInstall, StringComparison.OrdinalIgnoreCase) ||
                  (TryNormalizePath(standardDefault, out string normalizedStandard) &&
                   string.Equals(normalizedDefault, normalizedStandard, StringComparison.OrdinalIgnoreCase))));
            if (usesStandardOrSameDefault)
            {
                defaultInstall = existingInstall;
                if (existingData is not null) defaultData = existingData;
                if (existingReplays is not null) defaultReplays = existingReplays;
                AutoStart.IsChecked = HasExistingAutostartShortcut();
                string? savedLanguage = TryReadSavedLanguage(defaultData);
                if (savedLanguage is "en" or "ru")
                {
                    language = savedLanguage;
                    UiLanguage.Apply(language);
                }
            }
        }

        LanguagePicker.SelectedIndex = language == "ru" ? 1 : 0;
        InstallDirectory.Text = defaultInstall;
        DataDirectory.Text = defaultData;
        ReplaysDirectory.Text = defaultReplays;
        UpdateInstallModeUi();
    }

    internal static int Run(string installer, string defaultsFile)
    {
        try
        {
            var app = new Application();
            RewindThemeHelper.EnsureLoaded(app);
            var window = new SetupWindow(installer, defaultsFile);
            app.Run(window);
            return window._result;
        }
        catch (Exception error) when (error is IOException or UnauthorizedAccessException)
        {
            return 2;
        }
    }

    private void OnDragHeader(object sender, MouseButtonEventArgs e)
    {
        if (e.ButtonState == MouseButtonState.Pressed) DragMove();
    }

    private void OnBrowseInstall(object sender, RoutedEventArgs e) => Browse(InstallDirectory);
    private void OnBrowseData(object sender, RoutedEventArgs e) => Browse(DataDirectory);
    private void OnBrowseReplays(object sender, RoutedEventArgs e) => Browse(ReplaysDirectory);

    private void OnInstallDirectoryChanged(object sender, TextChangedEventArgs e) => UpdateInstallModeUi();

    private void OnLanguageChanged(object sender, SelectionChangedEventArgs e)
    {
        if (sender is ComboBox { SelectedItem: ComboBoxItem { Tag: string language } })
        {
            UiLanguage.Apply(language);
            if (_statusText is not null) Status.Text = _statusText();
        }
    }

    private void SetStatus(string key) => SetStatus(() => UiLanguage.Text(key));
    private void SetStatus(Func<string>? text) { _statusText = text; Status.Text = text?.Invoke() ?? ""; }

    private void Browse(TextBox field)
    {
        var dialog = new OpenFolderDialog { Title = UiLanguage.Text("Setup.ChooseFolder") };
        if (Directory.Exists(field.Text)) dialog.InitialDirectory = field.Text;
        if (dialog.ShowDialog(this) == true) field.Text = dialog.FolderName;
    }

    private bool IsUpgradeTarget(string rawInstallPath) =>
        _existingInstallDirectory is not null &&
        TryNormalizePath(rawInstallPath, out string normalized) &&
        string.Equals(normalized, _existingInstallDirectory, StringComparison.OrdinalIgnoreCase);

    private void UpdateInstallModeUi()
    {
        if (_result == 0 || HeadingText is null || UpdateHintText is null || InstallButton is null) return;
        bool upgrade = IsUpgradeTarget(InstallDirectory.Text);
        HeadingText.SetResourceReference(TextBlock.TextProperty, upgrade ? "Setup.UpdateHeading" : "Setup.Heading");
        UpdateHintText.Visibility = upgrade ? Visibility.Visible : Visibility.Collapsed;
        InstallButton.SetResourceReference(ContentControl.ContentProperty, upgrade ? "Setup.Update" : "Setup.Install");
    }

    private async void OnInstall(object sender, RoutedEventArgs e)
    {
        try
        {
            if (_installing) return;
            if (_result == 0)
            {
                Close();
                return;
            }

            if (!TryValidateFolders(InstallDirectory.Text, DataDirectory.Text, ReplaysDirectory.Text, out string[] folders))
            {
                SetStatus("Setup.InvalidFolders");
                return;
            }

            bool isUpgrade = _existingInstallDirectory is not null &&
                             string.Equals(folders[0], _existingInstallDirectory, StringComparison.OrdinalIgnoreCase);

            if (_existingInstallDirectory is not null && !isUpgrade)
            {
                SetStatus("Setup.Occupied");
                return;
            }

            if (!isUpgrade && IsDirectoryOccupiedByForeignFiles(folders[0]))
            {
                SetStatus("Setup.Occupied");
                return;
            }

            bool needsCloseRunning = isUpgrade && IsRewindRunningOrLocked(folders[0]);
            if (needsCloseRunning)
            {
                MessageBoxResult answer = MessageBox.Show(
                    this,
                    Localization.Text("Setup.CloseRunningPrompt"),
                    Localization.Text("Setup.Title"),
                    MessageBoxButton.YesNo,
                    MessageBoxImage.Question);
                if (answer != MessageBoxResult.Yes)
                {
                    SetStatus("Setup.CancelledRunning");
                    return;
                }
            }

            _installing = true;
            Options.IsEnabled = InstallButton.IsEnabled = false;
            CancelButton.IsEnabled = false;
            Progress.IsIndeterminate = true;
            Progress.Visibility = Visibility.Visible;
            try
            {
                if (needsCloseRunning)
                {
                    SetStatus("Setup.ClosingRunning");
                    if (!await StopInstalledRewindAsync(folders[0]))
                    {
                        SetStatus("Setup.CloseRunningFailed");
                        return;
                    }
                }

                SetStatus(isUpgrade ? "Setup.Updating" : "Setup.Installing");
                string setupLanguage = (string)((ComboBoxItem)LanguagePicker.SelectedItem).Tag;
                await File.WriteAllLinesAsync(_optionsFile, [..folders, AutoStart.IsChecked == true ? "1" : "0", setupLanguage], Encoding.Unicode);
                // GetOptions ожидает кавычки вокруг значения, если в пути есть пробелы.
                var start = new ProcessStartInfo(_installer)
                {
                    Arguments = $"/S /OPTIONS=\"{_optionsFile}\"",
                    UseShellExecute = false,
                    CreateNoWindow = true,
                };
                using Process process = Process.Start(start) ?? throw new SetupFailure("Setup.NsisFailed");
                await process.WaitForExitAsync();
                string? status = process.ExitCode switch
                {
                    0 => null,
                    1 => "Setup.Occupied",
                    3 => "Setup.InvalidFolders",
                    _ => "Setup.InstallFailed",
                };
                if (status is null) SetStatus((Func<string>?)null); else SetStatus(status);
                if (process.ExitCode == 0)
                {
                    _result = 0;
                    try
                    {
                        string language = (string)((ComboBoxItem)LanguagePicker.SelectedItem).Tag;
                        new LanguagePreferencesFile(Path.Combine(folders[1], "language.json")).SetInitialLanguage(language);
                    }
                    catch (Exception error) when (error is IOException or UnauthorizedAccessException)
                    {
                        SetStatus(() => Localization.Format("Setup.LanguageSaveFailed", error.Message));
                    }
                    InstalledLocation.Text = folders[0];
                    CompleteHeadingText.SetResourceReference(TextBlock.TextProperty, isUpgrade ? "Setup.Updated" : "Setup.Installed");
                    Options.Visibility = CancelButton.Visibility = Visibility.Collapsed;
                    Complete.Visibility = Visibility.Visible;
                    InstallButton.SetResourceReference(ContentControl.ContentProperty, "Setup.Done");
                }
            }
            catch (SetupFailure failure)
            {
                SetStatus(failure.CreateLocalizedText());
            }
            catch (Exception error)
            {
                SetStatus(() => Localization.Format("Setup.StartFailed", error.Message));
            }
            finally
            {
                _installing = false;
                Progress.Visibility = Visibility.Collapsed;
                Progress.IsIndeterminate = false;
                Options.IsEnabled = InstallButton.IsEnabled = CancelButton.IsEnabled = true;
            }
        }
        catch (Exception error)
        {
            SetStatus(() => Localization.Format("Setup.StartFailed", error.Message));
        }
    }

    private static void TryKillProcessTree(Process process)
    {
        try
        {
            if (!process.HasExited) process.Kill(entireProcessTree: true);
        }
        catch (Exception error) when (error is InvalidOperationException or Win32Exception)
        {
        }
    }

    private static bool TryValidateFolders(string rawInstall, string rawData, string rawReplays, out string[] normalized)
    {
        normalized = [];
        if (!TryNormalizeFixedFolder(rawInstall, out string install) ||
            !TryNormalizeFixedFolder(rawData, out string data) ||
            !TryNormalizeFixedFolder(rawReplays, out string replays))
        {
            return false;
        }

        if (AreEqualOrNested(install, data) || AreEqualOrNested(install, replays) || AreEqualOrNested(data, replays))
            return false;

        normalized = [install, data, replays];
        return true;
    }

    private static bool TryNormalizeFixedFolder(string raw, out string normalized)
    {
        normalized = "";
        if (!TryNormalizePath(raw, out string candidate)) return false;
        if (candidate.Length <= 2) return false;
        try
        {
            if (new DriveInfo(candidate[..3]).DriveType != DriveType.Fixed) return false;
        }
        catch (Exception error) when (error is IOException or ArgumentException)
        {
            return false;
        }
        normalized = candidate;
        return true;
    }

    private static bool TryNormalizePath(string raw, out string normalized)
    {
        normalized = "";
        string trimmed = raw.Trim();
        if (trimmed.Length < 3 || !char.IsAsciiLetter(trimmed[0]) || trimmed[1] != ':' || trimmed[2] != '\\' ||
            trimmed.Any(char.IsControl) || !Path.IsPathFullyQualified(trimmed))
        {
            return false;
        }
        try
        {
            string full = Path.GetFullPath(trimmed).TrimEnd('\\');
            if (full.Length < 2 || full[1] != ':') return false;
            normalized = full;
            return true;
        }
        catch (Exception error) when (error is ArgumentException or NotSupportedException or PathTooLongException)
        {
            return false;
        }
    }

    private static bool AreEqualOrNested(string first, string second) =>
        string.Equals(first, second, StringComparison.OrdinalIgnoreCase) ||
        first.StartsWith(second + "\\", StringComparison.OrdinalIgnoreCase) ||
        second.StartsWith(first + "\\", StringComparison.OrdinalIgnoreCase);

    private static bool IsDirectoryOccupiedByForeignFiles(string directory)
    {
        if (!Directory.Exists(directory)) return false;
        try
        {
            foreach (string entry in Directory.EnumerateFileSystemEntries(directory))
            {
                string name = Path.GetFileName(entry);
                if (string.Equals(name, "Data", StringComparison.OrdinalIgnoreCase)) continue;
                if (string.Equals(name, ".cache", StringComparison.OrdinalIgnoreCase) && IsOnlyLegacyMpvCache(entry)) continue;
                return true;
            }
            return false;
        }
        catch (Exception error) when (error is IOException or UnauthorizedAccessException)
        {
            return true;
        }
    }

    private static bool IsOnlyLegacyMpvCache(string cacheDir)
    {
        if (!Directory.Exists(cacheDir)) return false;
        foreach (string entry in Directory.EnumerateFileSystemEntries(cacheDir))
        {
            if (!string.Equals(Path.GetFileName(entry), "video", StringComparison.OrdinalIgnoreCase) || !Directory.Exists(entry))
                return false;
            foreach (string videoEntry in Directory.EnumerateFileSystemEntries(entry))
            {
                if (!string.Equals(Path.GetFileName(videoEntry), "mpv", StringComparison.OrdinalIgnoreCase) || !Directory.Exists(videoEntry))
                    return false;
            }
        }
        return true;
    }

    private static bool TryReadExistingInstallation(out string installDir, out string? dataDir, out string? replaysDir)
    {
        installDir = "";
        dataDir = null;
        replaysDir = null;
        try
        {
            using RegistryKey hkcu = RegistryKey.OpenBaseKey(RegistryHive.CurrentUser, RegistryView.Registry64);
            using RegistryKey? key = hkcu.OpenSubKey(UninstallRegistrySubKey);
            if (key?.GetValue("InstallLocation") is not string rawLocation || !TryNormalizePath(rawLocation, out string normalized))
                return false;
            if (!Directory.Exists(normalized) || !File.Exists(Path.Combine(normalized, "Rewind.exe")))
                return false;

            installDir = normalized;
            string pathsFile = Path.Combine(normalized, "install-paths.txt");
            if (File.Exists(pathsFile) && File.ReadAllLines(pathsFile) is [string rawData, string rawReplays, ..])
            {
                if (TryNormalizePath(rawData, out string normalizedData)) dataDir = normalizedData;
                if (TryNormalizePath(rawReplays, out string normalizedReplays)) replaysDir = normalizedReplays;
            }
            return true;
        }
        catch (Exception error) when (error is IOException or SecurityException or UnauthorizedAccessException)
        {
            return false;
        }
    }

    private static bool HasExistingAutostartShortcut()
    {
        string startup = Environment.GetFolderPath(Environment.SpecialFolder.Startup);
        return File.Exists(Path.Combine(startup, "Rewind.lnk")) ||
               File.Exists(Path.Combine(startup, "Rewind (Setup).lnk"));
    }

    private static string? TryReadSavedLanguage(string dataDirectory)
    {
        try
        {
            string languageFile = Path.Combine(dataDirectory, "language.json");
            if (!File.Exists(languageFile)) return null;
            return new LanguagePreferencesFile(languageFile).Load();
        }
        catch (Exception error) when (error is IOException or UnauthorizedAccessException or InvalidDataException)
        {
            return null;
        }
    }

    private static bool IsRewindRunningOrLocked(string installDirectory) =>
        IsFileLocked(Path.Combine(installDirectory, "Rewind.exe")) ||
        IsFileLocked(Path.Combine(installDirectory, "capture", "Rewind.CaptureWorker.exe")) ||
        FindInstalledProcesses(installDirectory).Count > 0;

    private static bool IsFileLocked(string filePath)
    {
        if (!File.Exists(filePath)) return false;
        try
        {
            using var stream = new FileStream(filePath, FileMode.Open, FileAccess.ReadWrite, FileShare.None);
            return false;
        }
        catch (Exception error) when (error is IOException or UnauthorizedAccessException)
        {
            return true;
        }
    }

    private static List<Process> FindInstalledProcesses(string installDirectory)
    {
        string rewindExe = Path.Combine(installDirectory, "Rewind.exe");
        string workerExe = Path.Combine(installDirectory, "capture", "Rewind.CaptureWorker.exe");
        int selfPid = Environment.ProcessId;
        var matches = new List<Process>();
        foreach (string name in new[] { "Rewind", "Rewind.CaptureWorker" })
        {
            foreach (Process candidate in Process.GetProcessesByName(name))
            {
                bool matched = false;
                try
                {
                    if (candidate.Id != selfPid && TryGetProcessImagePath(candidate.Id) is string imagePath &&
                        (string.Equals(imagePath, rewindExe, StringComparison.OrdinalIgnoreCase) ||
                         string.Equals(imagePath, workerExe, StringComparison.OrdinalIgnoreCase)))
                    {
                        matched = true;
                        matches.Add(candidate);
                    }
                }
                catch (Exception error) when (error is InvalidOperationException or Win32Exception)
                {
                }
                finally
                {
                    if (!matched) candidate.Dispose();
                }
            }
        }
        return matches;
    }

    private static async Task<bool> StopInstalledRewindAsync(string installDirectory)
    {
        List<Process> processes = FindInstalledProcesses(installDirectory);
        try
        {
            foreach (Process process in processes)
            {
                try { process.CloseMainWindow(); }
                catch (Exception error) when (error is InvalidOperationException or Win32Exception) { }
            }

            DateTime gracefulDeadline = DateTime.UtcNow.AddSeconds(3);
            while (DateTime.UtcNow < gracefulDeadline && processes.Any(IsProcessRunning))
                await Task.Delay(100);

            foreach (Process process in processes)
            {
                if (IsProcessRunning(process))
                {
                    TryKillProcessTree(process);
                    try
                    {
                        using var wait = new CancellationTokenSource(TimeSpan.FromSeconds(3));
                        await process.WaitForExitAsync(wait.Token);
                    }
                    catch (Exception error) when (error is OperationCanceledException or InvalidOperationException or Win32Exception) { }
                }
            }
        }
        finally
        {
            foreach (Process process in processes) process.Dispose();
        }

        for (int attempt = 0; attempt < 10; attempt++)
        {
            if (!IsRewindRunningOrLocked(installDirectory)) return true;
            await Task.Delay(200);
        }
        return !IsRewindRunningOrLocked(installDirectory);
    }

    private static bool IsProcessRunning(Process process)
    {
        try { return !process.HasExited; }
        catch (Exception error) when (error is InvalidOperationException or Win32Exception) { return false; }
    }

    private static string? TryGetProcessImagePath(int processId)
    {
        using SafeProcessHandle handle = OpenProcess(ProcessQueryLimitedInformation, false, processId);
        if (handle.IsInvalid) return null;
        char[] buffer = new char[1024];
        uint capacity = (uint)buffer.Length;
        return QueryFullProcessImageNameW(handle, 0, buffer, ref capacity)
            ? new string(buffer, 0, (int)capacity)
            : null;
    }

    private void OnClose(object sender, RoutedEventArgs e)
    {
        if (_installing) return;
        Close();
    }

    private void OnClosing(object? sender, CancelEventArgs e)
    {
        e.Cancel = _installing;
    }

    [LibraryImport("kernel32.dll", SetLastError = true)]
    private static partial SafeProcessHandle OpenProcess(uint desiredAccess, [MarshalAs(UnmanagedType.Bool)] bool inheritHandle, int processId);

    [LibraryImport("kernel32.dll", StringMarshalling = StringMarshalling.Utf16, SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static partial bool QueryFullProcessImageNameW(SafeProcessHandle process, uint flags, [Out] char[] exeName, ref uint size);
}
