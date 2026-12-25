using System.Diagnostics;
using System.Windows;

namespace Rewind.Preview;

public partial class OverlayWindow
{
    private DateTime _lastOutputRefresh;
    private int _microphoneRefreshVersion;
    private bool _outputRefreshInFlight;
    private string? _cachedDefaultOutput;
    private bool _defaultOutputFailed;

    private void SeedInitialMicrophoneChoice()
    {
        string? initialId = _captureSettings?.MicrophoneDeviceId;
        var initial = new AudioDeviceChoice(initialId, Localization.Text("Message.WindowsDefaultAutomatic"));
        MicrophonePicker.ItemsSource = new[] { initial };
        MicrophonePicker.SelectedItem = initial;
    }

    private void RefreshAudioDevices(bool force = false) => _ = RefreshAudioDevicesAsync(force);

    private async Task RefreshAudioDevicesAsync(bool force = false)
    {
        if (_capture is not null && !force) return;
        int version = ++_microphoneRefreshVersion;
        try
        {
            AudioDeviceChoice[] devices = await Task.Run(AudioDeviceCatalog.Microphones);
            await Dispatcher.InvokeAsync(() =>
            {
                if (_closing || version != _microphoneRefreshVersion) return;
                if (_capture is not null && !force) return;
                string? selected = MicrophonePicker.SelectedItem is AudioDeviceChoice choice ? choice.Id : _captureSettings?.MicrophoneDeviceId;
                bool previousReady = _captureUiReady;
                _captureUiReady = false;
                try
                {
                    MicrophonePicker.ItemsSource = devices;
                    MicrophonePicker.SelectedItem = devices.FirstOrDefault(device => device.Id == selected);
                    if (MicrophonePicker.SelectedItem is null)
                    {
                        var missing = new AudioDeviceChoice(selected, Localization.Text("Message.TheSelectedMicrophoneIsUnavailableReconnectTheDevice"));
                        MicrophonePicker.ItemsSource = devices.Append(missing).ToArray();
                        MicrophonePicker.SelectedItem = missing;
                    }
                }
                finally { _captureUiReady = previousReady; }
            });
        }
        catch (Exception error)
        {
            await Dispatcher.InvokeAsync(() =>
            {
                if (!_closing && version == _microphoneRefreshVersion)
                    SettingsMessageText.Text = Localization.Text("Message.CouldNotGetAudioDevices") + error.Message;
            });
        }
    }

    private void OnRefreshAudio(object sender, RoutedEventArgs args) => RefreshAudioDevices();

    private void OnWindowsSound(object sender, RoutedEventArgs args)
    {
        try { Process.Start(new ProcessStartInfo("ms-settings:sound") { UseShellExecute = true }); }
        catch (Exception error) { SettingsMessageText.Text = error.Message; }
    }

    private void RefreshDefaultOutputTooltip()
    {
        if (_cachedDefaultOutput is string name)
            WindowsSoundButton.ToolTip = Localization.Format("Format.WindowsAudioOutput", name);
        else if (_defaultOutputFailed)
            WindowsSoundButton.ToolTip = Localization.Text("Format.WindowsAudioUnavailable");
        else
            WindowsSoundButton.ToolTip = Localization.Text("Ui.WindowsSoundSettings");
    }

    private async Task RefreshDefaultOutputAsync()
    {
        if (_outputRefreshInFlight || _closing) return;
        _outputRefreshInFlight = true;
        _lastOutputRefresh = DateTime.UtcNow;
        try
        {
            string name = await Task.Run(AudioDeviceCatalog.DefaultOutput);
            await Dispatcher.InvokeAsync(() =>
            {
                if (_closing) return;
                _cachedDefaultOutput = name;
                _defaultOutputFailed = false;
                RefreshDefaultOutputTooltip();
            });
        }
        catch (Exception)
        {
            await Dispatcher.InvokeAsync(() =>
            {
                if (_closing) return;
                _cachedDefaultOutput = null;
                _defaultOutputFailed = true;
                RefreshDefaultOutputTooltip();
            });
        }
        finally
        {
            await Dispatcher.InvokeAsync(() => _outputRefreshInFlight = false);
        }
    }

    private void UpdateAudioStatus()
    {
        RefreshDefaultOutputTooltip();
        if (IsVisible && SettingsView.Visibility == Visibility.Visible && AudioSettings.Visibility == Visibility.Visible &&
            (DateTime.UtcNow - _lastOutputRefresh).TotalSeconds >= 2)
            _ = RefreshDefaultOutputAsync();
        bool recording = _capture?.Status is { Running: true, Recovering: false };
        AudioSourceStatus[] sources = recording ? _capture!.AudioStatus : _audioPreview?.Status ?? [];
        string[] names = ["system", "discord", "microphone"];
        System.Windows.Controls.TextBlock[] texts = [SystemSourceText, DiscordSourceText, MicrophoneSourceText];
        SystemAudioEnabled.ToolTip = DiscordAudioEnabled.IsChecked == true ? Localization.Text("Ui.AllWindowsApplicationsAndOutputsExceptDiscord") : Localization.Text("Message.AllWindowsApplicationsAndOutputsIncludingDiscord");
        MicrophonePicker.IsEnabled = _capture is null && !_captureBusy && MicrophoneEnabled.IsChecked == true;
        for (int index = 0; index < names.Length; index++)
        {
            AudioSourceStatus? source = sources.FirstOrDefault(source => source.Source == names[index]);
            texts[index].Text = source?.Warning ?? "";
            texts[index].Visibility = source?.Warning is null ? Visibility.Collapsed : Visibility.Visible;
        }
        string[] warnings = (recording ? sources : []).Where(source => source.Warning is not null)
            .Select(source => AudioCaptureDiagnostics.SourceName(source.Source) + ": " + source.Warning).ToArray();
        AudioCaptureStatusText.Text = warnings.Length > 0 ? string.Join("\n", warnings) : "";
        AudioCaptureStatusText.Visibility = warnings.Length > 0 ? Visibility.Visible : Visibility.Collapsed;
        UpdateAudioMeters();
    }

    private void UpdateAudioMeters()
    {
        AudioSourceStatus[] sources = _capture?.AudioStatus ?? _audioPreview?.Status ?? [];
        string[] names = ["system", "discord", "microphone"];
        AudioLevelBar[] levels = [SystemLevel, DiscordLevel, MicrophoneLevel];
        bool[] enabled = [SystemAudioEnabled.IsChecked == true, DiscordAudioEnabled.IsChecked == true, MicrophoneEnabled.IsChecked == true];
        for (int index = 0; index < names.Length; index++)
        {
            AudioSourceStatus? source = sources.FirstOrDefault(source => source.Source == names[index]);
            levels[index].Peak = source?.Peak ?? 0;
            levels[index].Visibility = enabled[index] ? Visibility.Visible : Visibility.Collapsed;
            string decibels = source is { Peak: > 0 } ? $"{20 * Math.Log10(source.Peak):F0} dBFS" : "−∞ dBFS";
            levels[index].ToolTip = (source?.Device ?? Localization.Text("Message.SourceIsOff")) + " · " + decibels;
        }
    }
}
