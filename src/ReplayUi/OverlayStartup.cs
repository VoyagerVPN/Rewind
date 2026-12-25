using System.IO;
using System.Runtime.InteropServices;
using System.Text.Json;
using System.Windows;

namespace Rewind.Preview;

public partial class OverlayWindow
{
    private StartupPreferences _startupPreferences = new();
    private StartupPreferencesFile _startupPreferencesFile = null!;
    private bool _startupPreferencesReady;

    private void InitializeStartupPreferences()
    {
        _startupPreferencesFile = new(Path.Combine(_diagnostics, "startup.json"));
        try { _startupPreferences = _startupPreferencesFile.Load(); }
        catch (Exception error) when (error is IOException or JsonException or UnauthorizedAccessException)
        { SettingsMessageText.Text = Localization.Text("Message.CouldNotReadStartupSettings") + error.Message; }
        AlwaysRecordAtStartup.IsChecked = _startupPreferences.AlwaysStartRecording;
        RefreshAutostartPresentation();
        _startupPreferencesReady = true;
    }

    private void RefreshAutostartPresentation()
    {
        bool previousReady = _startupPreferencesReady;
        _startupPreferencesReady = false;
        try
        {
            AutostartState state = WindowsAutostart.GetState();
            StartWithWindows.IsChecked = state == AutostartState.Enabled;
            StartWithWindowsHint.Text = state == AutostartState.BlockedByWindows
                ? Localization.Text("Message.AutostartDisabledInWindowsSettings")
                : Localization.Text("Ui.LaunchRewindInBackgroundAtWindowsSignIn");
        }
        catch (Exception error) when (error is IOException or UnauthorizedAccessException or COMException)
        {
            StartWithWindows.IsChecked = false;
            StartWithWindowsHint.Text = Localization.Text("Ui.LaunchRewindInBackgroundAtWindowsSignIn");
            _telemetry.Event("autostart-read-error", new { error.Message });
        }
        finally
        {
            _startupPreferencesReady = previousReady;
        }
    }

    private void OnStartWithWindowsChanged(object sender, RoutedEventArgs args)
    {
        if (!_startupPreferencesReady) return;
        bool desired = StartWithWindows.IsChecked == true;
        try
        {
            WindowsAutostart.SetEnabled(desired);
            SettingsMessageText.Text = "";
        }
        catch (Exception error) when (error is IOException or UnauthorizedAccessException or COMException)
        {
            SettingsMessageText.Text = Localization.Text("Message.CouldNotUpdateWindowsAutostart") + " " + error.Message;
            _telemetry.Event("autostart-write-error", new { desired, error.Message });
        }
        RefreshAutostartPresentation();
    }

    private void OnAlwaysRecordAtStartupChanged(object sender, RoutedEventArgs args)
    {
        if (!_startupPreferencesReady) return;
        SaveStartupPreferences(_startupPreferences with { AlwaysStartRecording = AlwaysRecordAtStartup.IsChecked == true });
        _startupPreferencesReady = false;
        AlwaysRecordAtStartup.IsChecked = _startupPreferences.AlwaysStartRecording;
        _startupPreferencesReady = true;
    }

    private void RememberRecordingState(bool enabled)
    {
        if (_startupPreferencesReady && _startupPreferences.LastRecordingEnabled != enabled)
            SaveStartupPreferences(_startupPreferences with { LastRecordingEnabled = enabled });
    }

    private void SaveStartupPreferences(StartupPreferences preferences)
    {
        try { _startupPreferencesFile.Save(preferences); _startupPreferences = preferences; }
        catch (Exception error) when (error is IOException or UnauthorizedAccessException)
        {
            SettingsMessageText.Text = Localization.Text("Message.CouldNotSaveStartupSettings") + error.Message;
            _telemetry.Event("startup-settings-error", new { error.Message });
        }
    }

    public async Task RestoreStartupRecordingAsync()
    {
        if (_startupPreferences.ShouldStartRecording && _capture is null) await ToggleCaptureAsync();
    }
}
