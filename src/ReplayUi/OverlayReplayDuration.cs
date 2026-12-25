using System.Diagnostics;
using System.Windows.Threading;

namespace Rewind.Preview;

public partial class OverlayWindow
{
    private const uint ReplayCancelKey = 0x43;

    private sealed class PendingReplayDuration(DesktopReplaySession capture, ReplayDurationSelection selection,
        long endTimestamp, nint foreground, string[]? screens, IDisposable[] history, ReplayDurationWindow window)
    {
        private int _cancelled;

        public DesktopReplaySession Capture { get; } = capture;
        public ReplayDurationSelection Selection { get; } = selection;
        public long EndTimestamp { get; } = endTimestamp;
        public nint Foreground { get; } = foreground;
        public string[]? Screens { get; } = screens;
        public IDisposable[] History { get; } = history;
        public ReplayDurationWindow Window { get; } = window;
        public bool IsCancelled => Volatile.Read(ref _cancelled) != 0;
        public void MarkCancelled() => Interlocked.Exchange(ref _cancelled, 1);
    }

    private PendingReplayDuration? _pendingReplayDuration;
    private LowLevelKeyboardHook? _replayDurationHook;
    private DispatcherTimer? _replayDurationWatchdog;

    private async void BeginReplayHotkey(HotkeyChord chord, bool allScreens, bool nativeMessage)
    {
        if (_pendingReplayDuration is not null || _closing) return;
        uint delay = nativeMessage ? unchecked((uint)Environment.TickCount - (uint)Native.GetMessageTime()) : 0;
        long endTimestamp = Stopwatch.GetTimestamp() - (long)(delay * (Stopwatch.Frequency / 1000d));
        nint foreground = Native.GetForegroundWindow();
        nint primary = Native.PrimaryMonitor();
        string[]? screens = null;
        var selection = new ReplayDurationSelection(_intervals);
        try
        {
            DesktopReplaySession capture = _capture ?? throw new InvalidOperationException(Localization.Text("Message.RecordingIsCurrentlyOff"));
            if (!allScreens)
            {
                CaptureMonitor? monitor = ResolveMonitorByHandle(primary);
                if (monitor is null) throw new InvalidOperationException(Localization.Text("Message.CouldNotIdentifyThePrimaryWindowsScreen"));
                screens = [monitor.DeviceName];
            }
            if ((chord.Modifiers & 1) == 0 || !LowLevelKeyboardHook.Down(0x12))
            {
                await SaveReplayAsync(selection.Seconds, allScreens, screens, endTimestamp, foreground);
                return;
            }

            var window = new ReplayDurationWindow(selection);
            IDisposable[] history;
            try { history = capture.HoldReplayHistory(endTimestamp, selection.Markers[^1], screens); }
            catch { window.Close(); throw; }
            var pending = new PendingReplayDuration(capture, selection, endTimestamp, foreground, screens, history, window);
            _pendingReplayDuration = pending;
            var pressed = new HashSet<uint>(new uint[] { 0x78, 0x7a, ReplayCancelKey }.Where(LowLevelKeyboardHook.Down));
            _replayDurationHook = new LowLevelKeyboardHook((key, down) =>
            {
                if (!down && (key == 0xa4 && !LowLevelKeyboardHook.Down(0xa5) ||
                    key == 0xa5 && !LowLevelKeyboardHook.Down(0xa4) || key == 0x12))
                {
                    if (!pending.IsCancelled)
                        Dispatcher.BeginInvoke(DispatcherPriority.Input, () => FinishReplayDurationSelection(pending));
                    return false;
                }
                if (key is not (0x78 or 0x7a or ReplayCancelKey) || key == ReplayCancelKey && !LowLevelKeyboardHook.Down(0x12))
                    return false;
                if (!down) pressed.Remove(key);
                else if (key == ReplayCancelKey)
                {
                    if (pressed.Add(key))
                    {
                        pending.MarkCancelled();
                        Dispatcher.BeginInvoke(DispatcherPriority.Input, () =>
                        {
                            if (ReferenceEquals(pending, _pendingReplayDuration))
                            {
                                pending.Selection.Cancel();
                                CancelReplayDurationSelection();
                            }
                        });
                    }
                }
                else if (pressed.Add(key)) Dispatcher.BeginInvoke(DispatcherPriority.Input, () =>
                {
                    if (ReferenceEquals(pending, _pendingReplayDuration) && !pending.IsCancelled && selection.Step(key == 0x78 ? -1 : 1))
                        window.UpdateSelection();
                });
                return true;
            });
            StartReplayDurationWatchdog();
            // Alt мог быть отпущен между WM_HOTKEY и установкой перехватчика.
            if (!LowLevelKeyboardHook.Down(0x12))
            {
                FinishReplayDurationSelection(pending);
                return;
            }
            window.ShowOnMonitor(foreground == 0 ? primary : Native.MonitorFromWindow(foreground, 2));
        }
        catch (Exception error)
        {
            CancelReplayDurationSelection();
            ReportReplaySaveError(error, "save-" + Guid.NewGuid().ToString("N"), allScreens, selection.Seconds, screens);
        }
    }

    private void StartReplayDurationWatchdog()
    {
        StopReplayDurationWatchdog();
        _replayDurationWatchdog = new DispatcherTimer(TimeSpan.FromMilliseconds(150), DispatcherPriority.Normal, (_, _) =>
        {
            if (_closing || _pendingReplayDuration is not PendingReplayDuration active)
            {
                StopReplayDurationWatchdog();
                return;
            }
            if (!LowLevelKeyboardHook.Down(0x12))
            {
                if (active.IsCancelled)
                {
                    active.Selection.Cancel();
                    CancelReplayDurationSelection();
                }
                else
                {
                    _telemetry.Event("replay-duration-watchdog-finish", new { seconds = active.Selection.Seconds });
                    FinishReplayDurationSelection(active);
                }
            }
        }, Dispatcher);
        _replayDurationWatchdog.Start();
    }

    private void StopReplayDurationWatchdog()
    {
        if (_replayDurationWatchdog is null) return;
        _replayDurationWatchdog.Stop();
        _replayDurationWatchdog = null;
    }

    private async void FinishReplayDurationSelection(PendingReplayDuration pending)
    {
        if (!ReferenceEquals(pending, _pendingReplayDuration)) return;
        if (pending.IsCancelled)
        {
            pending.Selection.Cancel();
            CancelReplayDurationSelection();
            return;
        }
        int? seconds = pending.Selection.Complete();
        CloseReplayDurationSelection(pending);
        try
        {
            if (seconds is int duration && ReferenceEquals(pending.Capture, _capture))
                await SaveReplayAsync(duration, pending.Screens is null, pending.Screens, pending.EndTimestamp, pending.Foreground);
        }
        catch (Exception error)
        {
            ReportReplaySaveError(error, "save-" + Guid.NewGuid().ToString("N"), pending.Screens is null, seconds, pending.Screens);
        }
        finally { ReleaseReplayDurationHistory(pending); }
    }

    private void CancelReplayDurationSelection()
    {
        if (_pendingReplayDuration is not PendingReplayDuration pending) return;
        pending.MarkCancelled();
        pending.Selection.Cancel();
        CloseReplayDurationSelection(pending);
        ReleaseReplayDurationHistory(pending);
    }

    private void CloseReplayDurationSelection(PendingReplayDuration pending)
    {
        StopReplayDurationWatchdog();
        _pendingReplayDuration = null;
        LowLevelKeyboardHook? hook = Interlocked.Exchange(ref _replayDurationHook, null);
        hook?.Dispose();
        try { pending.Window.Close(); }
        catch (InvalidOperationException) { }
    }

    private void ReleaseReplayDurationHistory(PendingReplayDuration pending)
    {
        foreach (IDisposable hold in pending.History)
        {
            try { hold.Dispose(); }
            catch (System.IO.IOException error) { _telemetry.Event("replay-history-release-error", new { error.Message }); }
            catch (UnauthorizedAccessException error) { _telemetry.Event("replay-history-release-error", new { error.Message }); }
        }
    }
}
