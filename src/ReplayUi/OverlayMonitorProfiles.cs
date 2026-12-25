using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;

namespace Rewind.Preview;

public partial class OverlayWindow
{
    private static readonly int[] StandardOutputHeights = [2160, 1440, 1080, 720, 480, 360];
    private static readonly object[] FpsChoices = [30, 60, 120];
    private readonly Dictionary<string, MonitorRecordingProfile> _monitorProfiles = [];
    private readonly Dictionary<string, MonitorProfileRow> _monitorRows = [];
    private string _lastMonitorRowCodec = "";
    private sealed record MonitorProfileRow(CheckBox Toggle, ListBox Resolution, ListBox Fps, TextBlock H264LimitNote);
    private sealed record ResolutionChoice(int Height, string Label) { public override string ToString() => Label; }
    private static string ProfileKey(MonitorRecordingProfile profile) => profile.Identity ?? profile.DeviceName;
    private MonitorRecordingProfile ProfileFor(CaptureMonitor monitor) => _monitorProfiles[monitor.Identity];

    private bool IsCodecSupported(string codec) =>
        _codecCapabilities.Any(entry => string.Equals(entry.Codec, codec, StringComparison.OrdinalIgnoreCase) && entry.Supported);

    private string EffectiveVideoCodec() =>
        CaptureSettings.ResolveVideoCodec(_draftVideoCodec, IsCodecSupported("hevc"));

    private static string CodecDisplayName(string codec) => codec switch
    {
        "hevc" => "HEVC",
        "av1" => "AV1",
        _ => "H.264",
    };

    private async Task RefreshCodecCapabilitiesAsync()
    {
        int adapterIndex = (_monitors.FirstOrDefault(monitor => monitor.Primary) ?? (_monitors.Count > 0 ? _monitors[0] : null))?.AdapterIndex ?? 0;
        if (_codecQueryInFlight || (_codecCapabilitiesAdapter == adapterIndex && !ReferenceEquals(_codecCapabilities, NativeCaptureBridge.FallbackCodecs)))
            return;
        _codecQueryInFlight = true;
        try
        {
            IReadOnlyList<VideoCodecCapability> probed = await NativeCaptureBridge.GetOrQueryCodecsAsync(adapterIndex,
                error => _telemetry.Event("codec-query-error", new { adapterIndex, error.Message }));
            if (_closing) return;
            _codecCapabilities = probed;
            _codecCapabilitiesAdapter = adapterIndex;
            SyncVideoCodecPicker();
            if (_monitors.Count > 0) RenderMonitorLayout();
        }
        finally
        {
            _codecQueryInFlight = false;
        }
    }

    private void SyncVideoCodecPicker()
    {
        _syncingVideoCodec = true;
        try
        {
            ComboBoxItem? target = null;
            foreach (ComboBoxItem item in VideoCodecPicker.Items.OfType<ComboBoxItem>())
            {
                string tag = item.Tag as string ?? "auto";
                if (tag == "auto")
                {
                    item.Content = Localization.Text("Ui.VideoCodecAuto");
                    item.IsEnabled = true;
                }
                else
                {
                    string display = CodecDisplayName(tag);
                    bool supported = tag == "h264" || IsCodecSupported(tag);
                    item.Content = supported ? display : Localization.Format("Format.VideoCodecUnavailable", display);
                    item.IsEnabled = supported || string.Equals(tag, _draftVideoCodec, StringComparison.OrdinalIgnoreCase);
                }
                if (string.Equals(tag, _draftVideoCodec, StringComparison.OrdinalIgnoreCase))
                    target = item;
            }
            if (target is not null) VideoCodecPicker.SelectedItem = target;

            if (_draftVideoCodec == "av1")
            {
                VideoCodecNote.Text = IsCodecSupported("av1")
                    ? Localization.Text("Message.VideoCodecAv1LegacyTransport")
                    : Localization.Format("Format.VideoCodecUnsupported", "AV1");
                VideoCodecNote.Visibility = Visibility.Visible;
            }
            else if (_draftVideoCodec == "hevc" && !IsCodecSupported("hevc"))
            {
                VideoCodecNote.Text = Localization.Format("Format.VideoCodecUnsupported", "HEVC");
                VideoCodecNote.Visibility = Visibility.Visible;
            }
            else if (_draftVideoCodec == "auto")
            {
                VideoCodecNote.Text = Localization.Format("Format.VideoCodecEffective", CodecDisplayName(EffectiveVideoCodec()));
                VideoCodecNote.Visibility = Visibility.Visible;
            }
            else
            {
                VideoCodecNote.Text = "";
                VideoCodecNote.Visibility = Visibility.Collapsed;
            }
        }
        finally { _syncingVideoCodec = false; }
    }

    private void OnVideoCodecChanged(object sender, SelectionChangedEventArgs args)
    {
        if (_syncingVideoCodec || !_captureUiReady || VideoCodecPicker.SelectedItem is not ComboBoxItem { Tag: string codec }) return;
        _draftVideoCodec = codec;
        SyncVideoCodecPicker();
        RefreshSettingsPresentation();
    }

    private static (int Width, int Height, bool ClampedForCodec) EffectiveOutputSize(CaptureMonitor monitor, int outputHeight, string codec)
    {
        if (monitor.Width <= 0 || monitor.Height <= 0) return (2, 2, false);
        int maxHeight = MonitorRecordingProfile.MaxHeightForCodec(codec);
        int height = Math.Min(maxHeight, outputHeight == 0 ? monitor.Height : Math.Min(outputHeight, monitor.Height));
        int rawWidth = Math.Max(2, (int)Math.Round(monitor.Width * (double)height / monitor.Height / 2.0) * 2);
        int rawHeight = Math.Max(2, height / 2 * 2);
        return MonitorRecordingProfile.ClampOutputSize(rawWidth, rawHeight, codec);
    }

    private void RefreshMonitorProfiles()
    {
        foreach (CaptureMonitor monitor in _monitors)
        {
            MonitorRecordingProfile? profile = _monitorProfiles.Values.FirstOrDefault(profile => profile.Identity == monitor.Identity ||
                profile.Identity is null && profile.DeviceName == monitor.DeviceName);
            if (profile is not null) _monitorProfiles.Remove(ProfileKey(profile));
            profile = profile is null ? new MonitorRecordingProfile(monitor.DeviceName, _captureSettings is null && monitor.Primary,
                _captureSettings is null && monitor.Primary ? 120 : 30, 0, monitor.Identity) : profile with { DeviceName = monitor.DeviceName, Identity = monitor.Identity };
            _monitorProfiles[monitor.Identity] = profile;
        }
        _draftVideoEnabled = _monitorProfiles.Values.Any(profile => profile.Enabled);
    }

    private string MonitorStateKey() =>
        (RecordingMonitorName() is null ? "idle" : "recording") + ":" + EffectiveVideoCodec() + ":" + string.Join('|', _monitorProfiles.Values.OrderBy(profile => profile.DeviceName));

    private void UpdateMonitorRows()
    {
        string effectiveCodec = EffectiveVideoCodec();
        int maxDimension = MonitorRecordingProfile.MaxDimensionForCodec(effectiveCodec);
        string codecLabel = CodecDisplayName(effectiveCodec);
        SyncVideoCodecPicker();
        CaptureMonitor[] ordered = _monitors.OrderBy(monitor => MonitorNumber(monitor.DeviceName)).ToArray();
        if (_lastMonitorRowCodec != effectiveCodec || !MonitorSwitches.Children.OfType<FrameworkElement>().Select(row => (CaptureMonitor)row.Tag).SequenceEqual(ordered))
        {
            _lastMonitorRowCodec = effectiveCodec;
            MonitorSwitches.Children.Clear(); _monitorRows.Clear();
            foreach (CaptureMonitor monitor in ordered)
            {
                var row = new StackPanel { Tag = monitor, Margin = new Thickness(0, 0, 0, 24) };
                var header = new Grid { MinHeight = 40, Margin = new Thickness(0, 0, 0, 10) };
                header.ColumnDefinitions.Add(new ColumnDefinition()); header.ColumnDefinitions.Add(new ColumnDefinition { Width = GridLength.Auto });
                var labels = new StackPanel { VerticalAlignment = VerticalAlignment.Center, Margin = new Thickness(0, 0, 12, 0) };
                labels.Children.Add(new TextBlock { Text = Localization.Text("Message.Screen") + MonitorNumber(monitor.DeviceName), FontSize = 16, FontWeight = FontWeights.SemiBold });
                labels.Children.Add(new TextBlock { Text = monitor.Name + (monitor.Primary ? Localization.Text("Message.Primary") : ""), FontSize = 12,
                    Foreground = (Brush)FindResource("Muted"), TextTrimming = TextTrimming.CharacterEllipsis, Margin = new Thickness(0, 3, 0, 0) });
                header.Children.Add(labels);
                var toggle = new CheckBox { Content = Localization.Text("Message.Record"), VerticalAlignment = VerticalAlignment.Center, ToolTip = Localization.Text("Message.IncludeThisScreenInReplayHistory") };
                System.Windows.Automation.AutomationProperties.SetName(toggle, Localization.Text("Message.Recording30f542b5") + monitor.DeviceName);
                void Change()
                {
                    if (_syncingMonitorSwitches) return;
                    _monitorProfiles[monitor.Identity] = ProfileFor(monitor) with { Enabled = toggle.IsChecked == true };
                    _draftVideoEnabled = _monitorProfiles.Values.Any(profile => profile.Enabled);
                    RefreshSettingsPresentation();
                }
                toggle.Checked += (_, _) => Change(); toggle.Unchecked += (_, _) => Change();
                Grid.SetColumn(toggle, 1); header.Children.Add(toggle); row.Children.Add(header);
                ListBox Selector(string name, object[] choices)
                {
                    var selector = new ListBox { Style = (Style)FindResource("SegmentedSelector"), ItemsSource = choices, MinHeight = 32 };
                    System.Windows.Automation.AutomationProperties.SetName(selector, name + " " + monitor.DeviceName);
                    return selector;
                }
                (_, int nativeOutHeight, _) = EffectiveOutputSize(monitor, 0, effectiveCodec);
                int topDisplayHeight = Math.Min(nativeOutHeight, monitor.Height);
                ResolutionChoice[] choices = new[] { new ResolutionChoice(0, topDisplayHeight + "p") }
                    .Concat(StandardOutputHeights.Where(height => height < topDisplayHeight).Select(height => new ResolutionChoice(height, height + "p"))).Reverse().ToArray();
                var resolution = Selector(Localization.Text("Message.Resolution"), choices.Cast<object>().ToArray());
                resolution.ToolTip = Localization.Format("Format.MonitorResolution", monitor.Width, monitor.Height);
                var fps = Selector(Localization.Text("Message.FrameRate"), FpsChoices);
                var quality = new Grid(); quality.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(95) }); quality.ColumnDefinitions.Add(new ColumnDefinition());
                quality.RowDefinitions.Add(new RowDefinition()); quality.RowDefinitions.Add(new RowDefinition());
                TextBlock Label(string text) => new() { Text = text, FontSize = 12, Foreground = (Brush)FindResource("Muted"), VerticalAlignment = VerticalAlignment.Center };
                quality.Children.Add(Label(Localization.Text("Message.Resolution"))); Grid.SetColumn(resolution, 1); quality.Children.Add(resolution);
                var fpsLabel = Label(Localization.Text("Message.Fps")); Grid.SetRow(fpsLabel, 1); quality.Children.Add(fpsLabel);
                fps.Margin = new Thickness(0, 6, 0, 0); Grid.SetColumn(fps, 1); Grid.SetRow(fps, 1); quality.Children.Add(fps);
                row.Children.Add(quality);
                var h264Note = new TextBlock
                {
                    FontSize = 12,
                    Foreground = (Brush)FindResource("Muted"),
                    TextWrapping = TextWrapping.Wrap,
                    Margin = new Thickness(0, 8, 0, 0),
                    Visibility = Visibility.Collapsed
                };
                row.Children.Add(h264Note);
                void SaveQuality()
                {
                    if (_syncingMonitorSwitches || !_captureUiReady || resolution.SelectedItem is not ResolutionChoice size || fps.SelectedItem is not int rate) return;
                    _monitorProfiles[monitor.Identity] = ProfileFor(monitor) with { OutputHeight = size.Height, Fps = rate };
                    RefreshSettingsPresentation();
                }
                resolution.SelectionChanged += (_, _) => SaveQuality(); fps.SelectionChanged += (_, _) => SaveQuality();
                _monitorRows[monitor.Identity] = new(toggle, resolution, fps, h264Note);
                MonitorSwitches.Children.Add(row);
            }
        }
        _syncingMonitorSwitches = true;
        try
        {
            foreach (CaptureMonitor monitor in ordered)
            {
                MonitorRecordingProfile profile = ProfileFor(monitor); MonitorProfileRow row = _monitorRows[monitor.Identity];
                row.Toggle.IsChecked = profile.Enabled;
                row.Resolution.SelectedItem = row.Resolution.Items.Cast<ResolutionChoice>().FirstOrDefault(choice => choice.Height == profile.OutputHeight) ?? row.Resolution.Items[row.Resolution.Items.Count - 1];
                row.Fps.SelectedItem = profile.Fps;
                row.Resolution.IsEnabled = row.Fps.IsEnabled = profile.Enabled;
                ((FrameworkElement)row.Resolution.Parent).Visibility = profile.Enabled ? Visibility.Visible : Visibility.Collapsed;
                (int outputWidth, int outputHeight, bool clamped) = EffectiveOutputSize(monitor, profile.OutputHeight, effectiveCodec);
                if (clamped)
                {
                    row.H264LimitNote.Text = Localization.Format("Format.CodecLimitNote", outputWidth, outputHeight, codecLabel, maxDimension);
                    row.H264LimitNote.Visibility = profile.Enabled ? Visibility.Visible : Visibility.Collapsed;
                    row.Resolution.ToolTip = Localization.Format("Format.MonitorResolutionClampedCodec", monitor.Width, monitor.Height, outputWidth, outputHeight, codecLabel, maxDimension);
                }
                else
                {
                    row.H264LimitNote.Text = "";
                    row.H264LimitNote.Visibility = Visibility.Collapsed;
                    row.Resolution.ToolTip = Localization.Format("Format.MonitorResolution", monitor.Width, monitor.Height);
                }
            }
        }
        finally { _syncingMonitorSwitches = false; }
    }
}
