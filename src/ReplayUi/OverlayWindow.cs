using System.ComponentModel;
using System.Diagnostics;
using System.Diagnostics.CodeAnalysis;
using System.IO;
using System.IO.Pipes;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.Json;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Controls.Primitives;
using System.Windows.Input;
using System.Windows.Interop;
using System.Windows.Media;
using System.Windows.Threading;

namespace Rewind.Preview;

[SuppressMessage("Design", "CA1001:Types that own disposable fields should be disposable", Justification = "WPF Window disposes owned resources during its Closing/Closed lifecycle.")]
public partial class OverlayWindow : Window
{
    private static readonly JsonSerializerOptions SingleInstanceJsonOptions = new() { PropertyNameCaseInsensitive = true };
    private readonly UiTelemetry _telemetry;
    private readonly string _diagnostics;
    private readonly uint _showInstanceMessage;
    private readonly uint _taskbarCreatedMessage;
    private CancellationTokenSource? _singleInstanceIpcCancellation;
    private ReplayPlayerView? _player;
    private readonly ReplayAudioOutput _playerAudioOutput = new();
    private readonly HashSet<Task> _closingPlayers = [];
    private CancellationTokenSource? _openClipCancellation;
    private int _openClipVersion;
    private bool _closing;
    private int _sessionEndingHandled;
    private bool _shutdownBlockActive;
    private long? _pendingOpen;
    private nint _previousForeground;
    private OutsideClickWatcher? _outsideClicks;
    private bool _recentViewDismissed;
    private readonly LanguagePreferencesFile _languagePreferencesFile;
    private bool _languageReady;
    private ContextMenu? _trayMenu;
    private MenuItem? _trayShowHideItem;
    private MenuItem? _trayRecordingItem;
    private MenuItem? _traySettingsItem;
    private MenuItem? _trayExitItem;

    public OverlayWindow(Clip[] clips, string diagnostics, string? replayDirectory = null)
    {
        _languagePreferencesFile = new LanguagePreferencesFile(Path.Combine(diagnostics, "language.json"));
        string language;
        string? languageError = null;
        try { language = _languagePreferencesFile.Load(); }
        catch (Exception error) when (error is IOException or UnauthorizedAccessException or JsonException)
        {
            language = System.Globalization.CultureInfo.CurrentUICulture.TwoLetterISOLanguageName == "ru" ? "ru" : "en";
            languageError = error.Message;
        }
        UiLanguage.Apply(language);
        RewindThemeHelper.EnsureLoaded(Application.Current);
        InitializeComponent();
        TestWindowActivation.Configure(this);
        InterfaceLanguagePicker.SelectedIndex = language == "ru" ? 1 : 0;
        _languageReady = true;
        if (languageError is not null) SettingsMessageText.Text = Localization.Text("Settings.LanguageLoadFailed") + " " + languageError;
        Title = "Rewind · " + AppVersion.Display;
        _diagnostics = diagnostics;
        _showInstanceMessage = Native.RegisterWindowMessage("Rewind.Show." + AppLaunchOptions.InstanceId(diagnostics));
        _taskbarCreatedMessage = Native.RegisterWindowMessage("TaskbarCreated");
        _telemetry = new UiTelemetry(Dispatcher, diagnostics, () => IsVisible || (_player?.IsVisible ?? false));
        InitializeCapture(clips, replayDirectory);
        InitializeHotkeys();
        InitializeStartupPreferences();
        InitializeAudioMonitoring();
        InitializeLibrary();
        RecentViewPopup.Closed += (_, _) =>
        {
            // При повторном нажатии Popup закрывается до Click своей кнопки.
            Point point = Mouse.GetPosition(RecentViewButton);
            _recentViewDismissed = Mouse.LeftButton == MouseButtonState.Pressed && new Rect(RecentViewButton.RenderSize).Contains(point);
        };
        SourceInitialized += (_, _) =>
        {
            HwndSource source = HwndSource.FromHwnd(new WindowInteropHelper(this).Handle);
            nint handle = source.Handle;
            long exStyle = Native.GetWindowLongPtr(handle, -20).ToInt64();
            // Скрываем оверлей из Alt + Tab (WS_EX_TOOLWINDOW без WS_EX_APPWINDOW).
            Native.SetWindowLongPtr(handle, -20, (nint)((exStyle | 0x00000080L) & ~0x00040000L));
            Native.SetWindowPos(handle, 0, 0, 0, 0, 0, 0x0001 | 0x0002 | 0x0004 | 0x0010 | 0x0020);
            if (_showInstanceMessage != 0 && !Native.ChangeWindowMessageFilterEx(handle, _showInstanceMessage, 1, 0))
                _telemetry.Event("uipi-filter-error", new { message = "show-instance", error = Marshal.GetLastWin32Error() });
            if (_taskbarCreatedMessage != 0 && !Native.ChangeWindowMessageFilterEx(handle, _taskbarCreatedMessage, 1, 0))
                _telemetry.Event("uipi-filter-error", new { message = "taskbar-created", error = Marshal.GetLastWin32Error() });
            source.AddHook(Hotkey);
            RegisterHotkeys(handle);
            InitializeTray(handle);
            DockToPrimaryMonitor();
        };
        Loaded += (_, _) => { _pendingOpen = Stopwatch.GetTimestamp(); CompositionTarget.Rendering += OnRendering; RenderClipCards(); };
        ContentRendered += (_, _) => DockToPrimaryMonitor();
        IsVisibleChanged += (_, _) =>
        {
            UpdateOutsideClickWatcher();
            UpdateTelemetryVisibility();
            if (IsVisible && !_closing) UpdateCaptureStatus();
        };
        Closed += (_, _) =>
        {
            _closing = true;
            ++_nativeOpeningVersion;
            ReleaseNativePrintBuffer();
            StopInterfaceMotion();
            StopSingleInstanceIpc();
            _usageCancellation?.Cancel();
            _identifyMonitorsCancellation?.Cancel();
            _powerResumeCancellation?.Cancel();
            if (_trayMenu is not null) _trayMenu.IsOpen = false;
            ClearShutdownBlockReason(new WindowInteropHelper(this).Handle);
            Interlocked.Exchange(ref _outsideClicks, null)?.Dispose();
            UnregisterHotkeys();
            Interlocked.Exchange(ref _replayDurationHook, null)?.Dispose();
            _captureTimer?.Stop();
            _settingsSaveTimer?.Stop();
            _audioMeterTimer?.Stop();
            AudioMonitorSession? audioPreview = Interlocked.Exchange(ref _audioPreview, null);
            if (audioPreview is not null)
            {
                try { Task.Run(async () => await audioPreview.DisposeAsync()).Wait(TimeSpan.FromSeconds(1)); }
                catch (Exception) { }
            }
            _scanCancellation?.Cancel();
            CancellationTokenSource? previewCancellation = Interlocked.Exchange(ref _previewCancellation, null);
            if (previewCancellation is not null)
            {
                try { previewCancellation.Cancel(); }
                catch (ObjectDisposedException) { }
                finally { previewCancellation.Dispose(); }
            }
            _catalogRefreshTimer?.Stop();
            _libraryIndex?.Dispose();
            _galleryPreviews.Clear(); _galleryPreviewOrder.Clear();
            _galleryWarmLoads.Clear();
            if (_libraryReady) SaveLibraryPreferences();
            Interlocked.Exchange(ref _tray, null)?.Dispose();
            _actionToasts?.Dispose();
            CompositionTarget.Rendering -= OnRendering;
            _playerAudioOutput.Dispose();
            _telemetry.Dispose();
        };
        Closing += OnCaptureClosing;
    }

    private void UpdateTelemetryVisibility() => _telemetry.SetVisible(!_closing && (IsVisible || (_player?.IsVisible ?? false)));

    private void OnInterfaceLanguageChanged(object sender, SelectionChangedEventArgs args)
    {
        if (!_languageReady || InterfaceLanguagePicker.SelectedItem is not ComboBoxItem { Tag: string language } || language == Localization.Language) return;
        try
        {
            _languagePreferencesFile.Save(language);
            UiLanguage.Apply(language);
            RefreshLanguagePresentation();
            SettingsMessageText.Text = "";
        }
        catch (Exception error) when (error is IOException or UnauthorizedAccessException)
        {
            _languageReady = false;
            InterfaceLanguagePicker.SelectedIndex = Localization.Language == "ru" ? 1 : 0;
            _languageReady = true;
            SettingsMessageText.Text = Localization.Text("Settings.LanguageSaveFailed") + " " + error.Message;
        }
    }

    private void RefreshLanguagePresentation()
    {
        SettingsLabel.Text = SettingsView.Visibility == Visibility.Visible || _libraryVisible ? Localization.Text("Message.Back") : Localization.Text("Ui.Settings");
        VersionDisplay.ToolTip = AppVersion.Details;
        foreach (HotkeyEditor editor in new[] { PanelHotkey, SaveHotkey, SaveAllHotkey, CaptureToggleHotkey, SettingsHotkey }
                     .Concat(PlayerHotkeyEditors.Children.OfType<Grid>().SelectMany(row => row.Children.OfType<HotkeyEditor>())))
            editor.RefreshLanguage();
        RenderHotkeys();
        RenderMarkerRows();
        IntervalTimeline.Redraw();
        MonitorSwitches.Children.Clear();
        RenderMonitorLayout();
        RefreshAutostartPresentation();
        RefreshDefaultOutputTooltip();
        RefreshAudioDevices(force: true);
        _lastOutputRefresh = DateTime.MinValue;
        UpdateCaptureStatus();
        if (_captureMessageProvider is not null) CaptureMessageText.Text = _captureMessageProvider();
        RefreshLibraryLanguageOptions();
        _lastGalleryLayout = null;
        ApplyCatalogSnapshot();
        _player?.RefreshLanguage();
        _actionToasts?.RefreshLanguage();
        RefreshTrayMenuLanguage();
    }

    public async Task OpenClipAsync(Clip clip)
    {
        int version = ++_openClipVersion;
        _openClipCancellation?.Cancel();
        using var cancellation = new CancellationTokenSource(); _openClipCancellation = cancellation;
        if (_player is null)
        {
            var created = new ReplayPlayerView(_telemetry, _diagnostics, _playerAudioOutput);
            _player = created;
            UpdateOutsideClickWatcher();
            UpdateTelemetryVisibility();
            created.CloseRequested += async (_, _) =>
            {
                try { if (_player == created) await ClosePlayerExtensionAsync(); }
                catch (Exception error) { _telemetry.Event("player-close-request-error", new { error.Message }); }
            };
            created.ExplorerOpened += (_, _) => { if (_player == created) HideOverlay(restoreFocus: false); };
            created.PlaybackHealthChanged += (_, _) => { if (created.CurrentVideo is string file) MarkPlaybackIssue(file); };
            created.ClipDeleted += async (_, args) =>
            {
                try { await OnPlayerClipDeletedAsync(created, args.File); }
                catch (Exception error) { _telemetry.Event("player-delete-error", new { error.Message }); }
            };
            PlayerContent.Content = created;
            PlayerHost.Visibility = Visibility.Visible;
        }
        ReplayPlayerView player = _player;
        player.PausePlayback();
        player.ShowLoading(clip);
        DockToPrimaryMonitor();
        try { if (_libraryReady) clip = await _libraryIndex.PreparePlaybackAsync(clip, cancellation.Token); if (player == _player && version == _openClipVersion) await player.LoadClipAsync(clip); }
        catch (OperationCanceledException) when (cancellation.IsCancellationRequested) { }
        catch (Exception error) { if (player == _player && version == _openClipVersion && !player.HasPlaybackError) player.ShowError(Localization.Text("Message.CouldNotOpenTheClipTryOpeningItAgain")); _telemetry.Event("player-open-error", new { error.Message }); }
        finally { if (ReferenceEquals(_openClipCancellation, cancellation)) _openClipCancellation = null; }
        if (!_closing && player == _player && version == _openClipVersion && !TestWindowActivation.Enabled) player.Focus();
    }

    private async Task OnPlayerClipDeletedAsync(ReplayPlayerView origin, string file)
    {
        if (_player == origin) await ClosePlayerExtensionAsync();
        for (int index = _clips.Count - 1; index >= 0; index--)
        {
            Clip clip = _clips[index]; Clip[] remaining = (clip.Screens ?? [clip]).Where(screen => !screen.Video.Equals(file, StringComparison.OrdinalIgnoreCase)).ToArray();
            if (remaining.Length == 0) _clips.RemoveAt(index);
            else _clips[index] = remaining[0] with { Screens = remaining.Length > 1 ? remaining : null };
        }
        try { await _libraryIndex.ScanAsync(CatalogRoots(), _clips.ToArray(), CancellationToken.None, true); ApplyCatalogSnapshot(); }
        catch (Exception error) { _telemetry.Event("player-delete-refresh-error", new { error.Message }); RenderClipCards(); }
    }

    public async Task ClosePlayerExtensionAsync()
    {
        ++_openClipVersion; _openClipCancellation?.Cancel();
        ReplayPlayerView? player = _player;
        if (player is null) return;
        // Освобождение декодера может ждать watchdog; интерфейс закрываем сразу.
        // Переносим закрываемый плеер в скрытый контейнер, чтобы его HWND жил до конца ClosePlayerAsync, не мешая новому плееру.
        PlayerHost.Visibility = Visibility.Collapsed; _player = null;
        if (ReferenceEquals(PlayerContent.Content, player)) PlayerContent.Content = null;
        if (player.Parent is null) ClosingPlayersHost.Children.Add(player);
        UpdateOutsideClickWatcher();
        UpdateTelemetryVisibility();
        if (!_closing) DockToPrimaryMonitor();
        Task cleanup = player.ClosePlayerAsync();
        _closingPlayers.Add(cleanup);
        try { await cleanup; }
        catch (Exception error) { _telemetry.Event("player-close-error", new { error.Message }); }
        finally
        {
            ClosingPlayersHost.Children.Remove(player);
            _closingPlayers.Remove(cleanup);
        }
    }

    private nint Hotkey(nint handle, int message, nint wParam, nint lParam, ref bool handled)
    {
        if (message is 0x0317 or 0x0318 && wParam != 0 && PrintNativeClient(wParam))
        {
            // Нативные дочерние поверхности печатает Windows, не RenderTargetBitmap WPF.
            if (message == 0x0317 && ((long)lParam & 0x10) != 0)
                Native.DefWindowProc(handle, message, wParam, (nint)0x10);
            handled = true; return 1;
        }
        if ((uint)message == _showInstanceMessage) { ShowOverlay(); handled = true; return 0; }
        if (_taskbarCreatedMessage != 0 && (uint)message == _taskbarCreatedMessage)
        {
            if (_tray is not null && !_closing)
            {
                try { _tray.Restore(); _telemetry.Event("tray-restored", new { }); }
                catch (Win32Exception error) { _telemetry.Event("tray-restore-error", new { error.Message }); }
            }
            handled = true; return 0;
        }
        if (message == 0x0218) // WM_POWERBROADCAST
        {
            long powerEvent = wParam.ToInt64();
            if (powerEvent == 0x0004) OnPowerSuspend(); // PBT_APMSUSPEND
            else if (powerEvent is 0x0012 or 0x0007) OnPowerResume(); // PBT_APMRESUMEAUTOMATIC / PBT_APMRESUMESUSPEND
            return 0;
        }
        if (message == 0x0011) // WM_QUERYENDSESSION
        {
            if (_capture?.Status.SavesInProgress > 0) SetShutdownBlockReason(handle);
            return 0;
        }
        if (message == 0x0016) // WM_ENDSESSION
        {
            if (wParam != 0) HandleSessionEnding();
            else ClearShutdownBlockReason(handle);
            return 0;
        }
        if (message is 0x007E or 0x02E0)
        {
            Dispatcher.BeginInvoke(DispatcherPriority.Loaded, DockToPrimaryMonitor);
            Dispatcher.BeginInvoke(DispatcherPriority.Background, () => RefreshMonitors(force: true));
        }
        if (message == TrayIndicator.CallbackMessage)
        {
            int trayEvent = (int)((long)lParam & 0xffff);
            if (trayEvent is 0x0202 or 0x0203) { ShowOverlay(); handled = true; }
            else if (trayEvent is 0x0205 or 0x007B) { ShowTrayMenu(); handled = true; }
        }
        if (message == 0x0312) handled = DispatchHotkey((int)wParam, nativeMessage: true);
        return 0;
    }

    private void EnsureTrayMenu()
    {
        if (_trayMenu is not null) return;
        _trayShowHideItem = new MenuItem();
        _trayShowHideItem.Click += (_, _) => { if (IsVisible) HideOverlay(); else ShowOverlay(); };
        _trayRecordingItem = new MenuItem();
        _trayRecordingItem.Click += OnCaptureToggle;
        _traySettingsItem = new MenuItem();
        _traySettingsItem.Click += (_, _) =>
        {
            ShowOverlay();
            if (SettingsView.Visibility != Visibility.Visible) OnSettings(this, new RoutedEventArgs());
        };
        _trayExitItem = new MenuItem();
        _trayExitItem.Click += (_, _) => Close();

        var menu = new ContextMenu { Placement = PlacementMode.MousePoint };
        menu.Items.Add(_trayShowHideItem);
        menu.Items.Add(_trayRecordingItem);
        menu.Items.Add(_traySettingsItem);
        menu.Items.Add(new Separator());
        menu.Items.Add(_trayExitItem);
        menu.Opened += (_, _) =>
        {
            if (PresentationSource.FromVisual(menu) is HwndSource popupSource && popupSource.Handle != 0)
                Native.SetForegroundWindow(popupSource.Handle);
        };
        _trayMenu = menu;
        RefreshTrayMenuLanguage();
    }

    private void RefreshTrayMenuLanguage()
    {
        if (_trayMenu is null || _trayShowHideItem is null || _trayRecordingItem is null || _traySettingsItem is null || _trayExitItem is null) return;
        _trayShowHideItem.Header = IsVisible ? Localization.Text("Tray.Hide") : Localization.Text("Tray.Show");
        _trayRecordingItem.Header = _capture is null ? Localization.Text("Tray.StartRecording") : Localization.Text("Tray.StopRecording");
        _trayRecordingItem.IsEnabled = !_closing && !_captureBusy && (_capture is not null || _draftVideoEnabled && (_monitors.Count > 0 || _captureFailure is not null));
        _traySettingsItem.Header = Localization.Text("Ui.Settings");
        _trayExitItem.Header = Localization.Text("Ui.ExitRewind");
    }

    private void ShowTrayMenu()
    {
        if (_closing) return;
        EnsureTrayMenu();
        RefreshTrayMenuLanguage();
        nint handle = new WindowInteropHelper(this).Handle;
        if (handle != 0 && Native.IsWindow(handle)) Native.SetForegroundWindow(handle);
        _trayMenu!.IsOpen = true;
    }

    private void SetShutdownBlockReason(nint handle)
    {
        if (_shutdownBlockActive || handle == 0 || !Native.IsWindow(handle)) return;
        if (Native.ShutdownBlockReasonCreate(handle, Localization.Text("Message.ShutdownBlockSavingReplay")))
            _shutdownBlockActive = true;
    }

    private void ClearShutdownBlockReason(nint handle)
    {
        if (!_shutdownBlockActive) return;
        _shutdownBlockActive = false;
        if (handle != 0 && Native.IsWindow(handle))
            Native.ShutdownBlockReasonDestroy(handle);
    }

    internal void HandleSessionEnding()
    {
        if (Interlocked.Exchange(ref _sessionEndingHandled, 1) != 0) return;
        _closing = true;
        _captureCloseAllowed = true;
        _resumeRecordingAfterSleep = false;
        StopSingleInstanceIpc();
        _powerResumeCancellation?.Cancel();
        _identifyMonitorsCancellation?.Cancel();
        _usageCancellation?.Cancel();
        _scanCancellation?.Cancel();
        _previewCancellation?.Cancel();
        nint handle = Dispatcher.CheckAccess() ? new WindowInteropHelper(this).Handle : 0;
        if (_capture?.Status.SavesInProgress > 0) SetShutdownBlockReason(handle);
        try
        {
            if (Dispatcher.CheckAccess())
            {
                if (_trayMenu is not null) _trayMenu.IsOpen = false;
                CancelReplayDurationSelection();
                _captureTimer?.Stop();
                _settingsSaveTimer?.Stop();
                _audioMeterTimer?.Stop();
                _catalogRefreshTimer?.Stop();
                if (_capture is null && !_captureBusy && _pendingAutoSettings is not null) SaveAutomaticSettings();
                if (_libraryReady) SaveLibraryPreferences();
                Interlocked.Exchange(ref _outsideClicks, null)?.Dispose();
                UnregisterHotkeys();
            }
            else
            {
                Interlocked.Exchange(ref _outsideClicks, null)?.Dispose();
                EmergencyReleaseHotkeys();
            }

            DesktopReplaySession? capture = _capture;
            _capture = null;
            if (capture is not null)
            {
                try { Task.Run(async () => await capture.DisposeAsync()).Wait(TimeSpan.FromSeconds(4)); }
                catch (Exception error) { _telemetry.Event("session-ending-capture-error", new { error.Message }); }
            }

            AudioMonitorSession? audioPreview = Interlocked.Exchange(ref _audioPreview, null);
            if (audioPreview is not null)
            {
                try { Task.Run(async () => await audioPreview.DisposeAsync()).Wait(TimeSpan.FromSeconds(1)); }
                catch (Exception) { }
            }

            Interlocked.Exchange(ref _tray, null)?.Dispose();
            if (Dispatcher.CheckAccess()) _actionToasts?.Dispose();
        }
        finally
        {
            ClearShutdownBlockReason(handle);
        }
    }

    internal void EmergencyCleanupForCrash()
    {
        try { StopSingleInstanceIpc(); }
        catch { }
        try { Interlocked.Exchange(ref _tray, null)?.Dispose(); }
        catch { }
        try { Interlocked.Exchange(ref _outsideClicks, null)?.Dispose(); }
        catch { }
        EmergencyReleaseHotkeys();
    }

    internal void StartSingleInstanceIpc(string instanceId)
    {
        if (_closing || _singleInstanceIpcCancellation is not null) return;
        var cts = new CancellationTokenSource();
        if (Interlocked.CompareExchange(ref _singleInstanceIpcCancellation, cts, null) is not null)
        {
            cts.Dispose();
            return;
        }
        string pipeName = Program.SingleInstancePipeName(instanceId);
        _ = Task.Run(async () =>
        {
            try { await RunSingleInstanceIpcLoopAsync(pipeName, cts.Token).ConfigureAwait(false); }
            finally { cts.Dispose(); }
        });
    }

    private void StopSingleInstanceIpc()
    {
        CancellationTokenSource? cts = Interlocked.Exchange(ref _singleInstanceIpcCancellation, null);
        if (cts is null) return;
        try { cts.Cancel(); }
        catch (ObjectDisposedException) { }
    }

    private async Task RunSingleInstanceIpcLoopAsync(string pipeName, CancellationToken cancellationToken)
    {
        while (!cancellationToken.IsCancellationRequested)
        {
            try
            {
                await using var server = new NamedPipeServerStream(
                    pipeName,
                    PipeDirection.In,
                    1,
                    PipeTransmissionMode.Byte,
                    PipeOptions.Asynchronous | PipeOptions.CurrentUserOnly);
                while (!cancellationToken.IsCancellationRequested)
                {
                    await server.WaitForConnectionAsync(cancellationToken).ConfigureAwait(false);
                    try
                    {
                        using var readCts = CancellationTokenSource.CreateLinkedTokenSource(cancellationToken);
                        readCts.CancelAfter(TimeSpan.FromSeconds(2));
                        string payload = await ReadSingleInstancePayloadAsync(server, readCts.Token).ConfigureAwait(false);
                        SingleInstanceCommand? command = TryParseSingleInstanceCommand(payload);
                        if (command is { Show: true })
                        {
                            _ = Dispatcher.BeginInvoke(DispatcherPriority.Normal, () => ApplySingleInstanceCommand(command));
                        }
                    }
                    catch (OperationCanceledException) when (!cancellationToken.IsCancellationRequested)
                    {
                        _telemetry.Event("single-instance-ipc-timeout", new { });
                    }
                    catch (IOException error)
                    {
                        _telemetry.Event("single-instance-ipc-read-error", new { error.Message });
                    }
                    finally
                    {
                        if (server.IsConnected)
                        {
                            try { server.Disconnect(); }
                            catch (IOException) { }
                            catch (ObjectDisposedException) { }
                        }
                    }
                }
            }
            catch (OperationCanceledException) when (cancellationToken.IsCancellationRequested)
            {
                break;
            }
            catch (Exception error) when (error is IOException or UnauthorizedAccessException or ObjectDisposedException)
            {
                _telemetry.Event("single-instance-ipc-error", new { error.Message });
                try { await Task.Delay(250, cancellationToken).ConfigureAwait(false); }
                catch (OperationCanceledException) { break; }
            }
        }
    }

    private static async Task<string> ReadSingleInstancePayloadAsync(NamedPipeServerStream server, CancellationToken cancellationToken)
    {
        const int maxPayloadBytes = 4096;
        byte[] buffer = new byte[maxPayloadBytes + 1];
        int total = 0;
        while (total < buffer.Length)
        {
            int read = await server.ReadAsync(buffer.AsMemory(total, buffer.Length - total), cancellationToken).ConfigureAwait(false);
            if (read == 0) break;
            total += read;
        }
        if (total == 0 || total > maxPayloadBytes) return "";
        return Encoding.UTF8.GetString(buffer, 0, total);
    }

    private SingleInstanceCommand? TryParseSingleInstanceCommand(string payload)
    {
        if (string.IsNullOrWhiteSpace(payload)) return null;
        try { return JsonSerializer.Deserialize<SingleInstanceCommand>(payload, SingleInstanceJsonOptions); }
        catch (JsonException error)
        {
            _telemetry.Event("single-instance-ipc-parse-error", new { error.Message });
            return null;
        }
    }

    private void ApplySingleInstanceCommand(SingleInstanceCommand command)
    {
        if (_closing) return;
        if (!string.IsNullOrWhiteSpace(command.Section))
        {
            try { ShowSettingsSection(command.Section); }
            catch (ArgumentException error) { _telemetry.Event("single-instance-invalid-section", new { command.Section, error.Message }); }
        }
        if (command.Show) ShowOverlay();
    }

    public void ShowOverlay()
    {
        using var timing = _telemetry.Measure("overlay-show");
        bool opening = !IsVisible;
        if (opening) new WindowInteropHelper(this).EnsureHandle();
        _previousForeground = Native.GetForegroundWindow();
        _pendingOpen = Stopwatch.GetTimestamp();
        CompositionTarget.Rendering -= OnRendering;
        CompositionTarget.Rendering += OnRendering;
        DockToPrimaryMonitor();
        // Открытие по горячей клавише не лишает игру фокуса и фонового звука.
        // Нативную поверхность плеера показываем сразу: AnimateWindow печатает её повторно.
        bool animate = opening && _player is null && SystemParameters.ClientAreaAnimation;
        if (animate) SetOpeningCloaked(true);
        try
        {
            Show();
            RenderClipCards();
            DockToPrimaryMonitor();
            if (animate) QueueNativeOpening();
        }
        catch { if (animate) CancelNativeOpening(); throw; }
        if (SettingsView.Visibility == Visibility.Visible && StorageSettings.Visibility == Visibility.Visible) _ = RefreshStorageUsageAsync();
    }

    private void UpdateOutsideClickWatcher()
    {
        if (TestWindowActivation.Enabled) return;
        if (_closing || !IsVisible || _player is not null)
        { Interlocked.Exchange(ref _outsideClicks, null)?.Dispose(); return; }
        nint handle = new WindowInteropHelper(this).Handle;
        if (handle == 0 || _outsideClicks is not null) return;
        try
        {
            _outsideClicks = new OutsideClickWatcher(handle, Dispatcher, () =>
            {
                if (!_closing && IsVisible && _player is null) HideOverlay(restoreFocus: false);
            });
        }
        catch (Win32Exception error) { _telemetry.Event("outside-click-error", new { error.Message }); }
    }

    public void HideOverlay(bool restoreFocus = true)
    {
        CancelAllHotkeyCaptures();
        _usageCancellation?.Cancel();
        // Скрытие не разрушает галерею: готовые карточки и текущая подготовка остаются живыми.
        _player?.PausePlayback();
        CompositionTarget.Rendering -= OnRendering;
        _pendingOpen = null;
        Hide();
        CancelNativeOpening();
        StopInterfaceMotion();
        if (restoreFocus && Native.GetForegroundWindow() == new WindowInteropHelper(this).Handle && _previousForeground != 0 && _previousForeground != new WindowInteropHelper(this).Handle)
            Native.SetForegroundWindow(_previousForeground);
        _telemetry.Event("hidden", new { playing = false });
    }

    private void DockToPrimaryMonitor()
    {
        if (_closing) return;
        using var timing = _telemetry.Measure("panel-dock");
        nint handle = new WindowInteropHelper(this).Handle;
        if (handle == 0 || !Native.IsWindow(handle)) return;
        nint primary = Native.PrimaryMonitor();
        if (primary == 0)
        {
            _telemetry.Event("panel-dock-error", new { stage = "PrimaryMonitor", error = Marshal.GetLastWin32Error() });
            return;
        }
        var info = new Native.MonitorInfo { Size = Marshal.SizeOf<Native.MonitorInfo>() };
        if (!Native.GetMonitorInfo(primary, ref info))
        {
            _telemetry.Event("panel-dock-error", new { stage = "GetMonitorInfo", error = Marshal.GetLastWin32Error() });
            return;
        }
        uint dpi = Native.GetDpiForWindow(handle);
        double scale = dpi == 0 ? 1 : dpi / 96.0;
        PanelBounds compact = PanelGeometry.ForMonitor(info.Monitor.Left, info.Monitor.Top,
            info.Monitor.Right - info.Monitor.Left, info.Monitor.Bottom - info.Monitor.Top, scale, playerVisible: false);
        SidebarColumn.Width = new GridLength(compact.Width / scale);
        PlayerHost.Height = PanelGeometry.PlayerSurfaceHeight(info.Monitor.Right - info.Monitor.Left - compact.Width, info.Monitor.Bottom - info.Monitor.Top, scale) / scale;
        PanelBounds bounds = PanelGeometry.ForMonitor(info.Monitor.Left, info.Monitor.Top,
            info.Monitor.Right - info.Monitor.Left, info.Monitor.Bottom - info.Monitor.Top,
            scale, playerVisible: _player is not null);
        // rcMonitor включает всю высоту экрана, в отличие от рабочей области без панели задач.
        // Поднимаем внутри topmost-группы, включая окна панели задач, не активируя приложение.
        if (!Native.SetWindowPos(handle, new nint(-1), bounds.Left, bounds.Top, bounds.Width, bounds.Height, 0x0010))
        {
            _telemetry.Event("panel-dock-error", new { stage = "SetWindowPos", error = Marshal.GetLastWin32Error() });
            return;
        }
        try
        {
            OverlayWindowRegion.Apply(handle, compact.Width, bounds.Height, _player is null ? null : PanelGeometry.PlayerSurfaceBounds(bounds.Width, bounds.Height, scale));
        }
        catch (Win32Exception error)
        {
            _telemetry.Event("panel-dock-error", new { stage = "SetWindowRgn", error = error.NativeErrorCode, error.Message });
            return;
        }
        if (Native.GetWindowRect(handle, out Native.Rect actual))
            _telemetry.Event("panel-docked", new { dpi, expected = bounds,
                actual = new PanelBounds(actual.Left, actual.Top, actual.Right - actual.Left, actual.Bottom - actual.Top) });
    }

    private void OnRendering(object? sender, EventArgs args)
    {
        if (_pendingOpen is not long start) return;
        double milliseconds = Stopwatch.GetElapsedTime(start).TotalMilliseconds;
        _pendingOpen = null;
        CompositionTarget.Rendering -= OnRendering;
        _telemetry.Opening(milliseconds);
    }
    private void OnRecentViewOptions(object sender, RoutedEventArgs args)
    {
        bool dismissed = _recentViewDismissed; _recentViewDismissed = false;
        RecentViewPopup.IsOpen = !dismissed && !RecentViewPopup.IsOpen;
    }
    private void OnRecentViewKeyDown(object sender, KeyEventArgs args)
    {
        if (args.Key != Key.Escape) return;
        RecentViewPopup.IsOpen = false; RecentViewButton.Focus(); args.Handled = true;
    }
    private void OnHide(object sender, RoutedEventArgs args) => HideOverlay();
    private void OnExit(object sender, RoutedEventArgs args) => Close();
    private void OnKeyDown(object sender, KeyEventArgs args)
    {
        if (args.Key == Key.Escape) { HideOverlay(); args.Handled = true; }
    }
}
