using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.IO.Pipes;
using System.Runtime.InteropServices;
using System.Text.Json;
using System.Threading.Channels;

namespace Rewind.Preview;

internal static class VideoWorker
{
    public static async Task RunAsync(string pipeName, int parentId)
    {
        // SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX
        _ = SetErrorMode(0x8003);
        using var clock = new VideoPlaybackClock(active: false);
        _ = ExitWithParentAsync(parentId);
        using var pipe = new NamedPipeClientStream(".", pipeName, PipeDirection.InOut, PipeOptions.Asynchronous);
        await pipe.ConnectAsync(10000);
        using var reader = new StreamReader(pipe, leaveOpen: true);
        using var writer = new StreamWriter(pipe, leaveOpen: true) { AutoFlush = true };
        string? traceFolder = Environment.GetEnvironmentVariable("REWIND_VIDEO_TRACE_FOLDER");
        if (traceFolder is not null) Directory.CreateDirectory(traceFolder);
        await using StreamWriter? traceWriter = traceFolder is null ? null : new StreamWriter(new FileStream(
            Path.Combine(traceFolder, "mpv-" + Environment.ProcessId + ".jsonl"), FileMode.Create, FileAccess.Write, FileShare.Read));
        if (traceWriter is not null) traceWriter.AutoFlush = true;
        var messages = Channel.CreateUnbounded<VideoMessage>(new() { SingleReader = true });
        using var cancellation = new CancellationTokenSource();
        using var pulseWake = new SemaphoreSlim(0, 1);
        void WakePulse()
        {
            if (pulseWake.CurrentCount == 0)
            {
                try { pulseWake.Release(); }
                catch (SemaphoreFullException) { }
                catch (ObjectDisposedException) { }
            }
        }
        Task output = Task.Run(async () =>
        {
            try { await foreach (VideoMessage message in messages.Reader.ReadAllAsync()) await writer.WriteLineAsync(JsonSerializer.Serialize(message)); }
            catch (Exception error) when (error is IOException or OperationCanceledException) { }
        });
        MpvVideo? video = null; VideoOverlayCompatibility? overlay = null; Task? pulse = null; int ready = 0; int pausedState = 1; int endedSent = 0;
        try
        {
            while (await reader.ReadLineAsync() is string line)
            {
                VideoCommand command = JsonSerializer.Deserialize<VideoCommand>(line) ?? throw new IOException(Localization.Text("Message.EmptyCommand"));
                if (traceWriter is not null) await traceWriter.WriteLineAsync(JsonSerializer.Serialize(new { utc = DateTime.UtcNow, stage = "issued", command.Kind, command.Id, command.Time, command.Paused }));
                try
                {
                    switch (command.Kind)
                    {
                        case "language":
                            if (command.Language is "en" or "ru") Localization.SetLanguage(command.Language);
                            break;
                        case "open":
                            if (!command.Headless && command.Handle == 0) throw new InvalidOperationException(Localization.Text("Message.CouldNotPrepareTheVideoSurface"));
                            messages.Writer.TryWrite(new("opening"));
                            Volatile.Write(ref pausedState, 1);
                            Volatile.Write(ref endedSent, 0);
                            clock.SetActive(false);
                            long openStamp = Stopwatch.GetTimestamp();
                            VideoFileIdentity? before = command.AllowDamaged ? null : VideoProbeCache.ReadIdentity(command.File!);
                            bool probeCached = !command.AllowDamaged && VideoProbeCache.Matches(command.Validation, command.File!, command.Time / 1000d, before);
                            if (!command.AllowDamaged && !probeCached) await VideoRecovery.ProbeInIsolatedWorkerAsync(command.File!, command.Time / 1000d, cancellation.Token);
                            double probeMs = Stopwatch.GetElapsedTime(openStamp).TotalMilliseconds;
                            string? configuredCache = Environment.GetEnvironmentVariable("REWIND_VIDEO_CACHE");
                            string cache = !string.IsNullOrWhiteSpace(configuredCache)
                                ? configuredCache
                                : Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "Rewind", "Cache", "video");
                            video = new(new nint(command.Handle), cache, command.Software, command.Headless);
                            MpvVideo active = video;
                            pulse = Task.Run(async () =>
                            {
                                try
                                {
                                    long lastTime = long.MinValue;
                                    uint lastVout = uint.MaxValue;
                                    long? lastDropped = null;
                                    long lastSent = 0;
                                    while (!cancellation.IsCancellationRequested)
                                    {
                                        if (active.Fault is string fault)
                                        {
                                            messages.Writer.TryWrite(new("error", Error: Localization.Text("Message.TheVideoPlayerCouldNotCompleteTheActionTryAnotherPositionOrRestar"), Details: fault));
                                            return;
                                        }
                                        bool isPaused = Volatile.Read(ref pausedState) != 0;
                                        long time = (long)(active.PositionSeconds * 1000);
                                        uint vout = Volatile.Read(ref ready) != 0 ? 1u : 0u;
                                        // mpv не предоставляет честных суммарных decoded/displayed counters.
                                        long? dropped = active.Counters.Dropped;
                                        bool hasEnded = active.HasEnded;
                                        if (hasEnded)
                                        {
                                            Volatile.Write(ref pausedState, 1);
                                            clock.SetActive(false);
                                            isPaused = true;
                                            if (Interlocked.Exchange(ref endedSent, 1) == 0) messages.Writer.TryWrite(new("ended"));
                                        }
                                        else
                                        {
                                            Volatile.Write(ref endedSent, 0);
                                        }
                                        bool changed = time != lastTime || vout != lastVout || dropped != lastDropped;
                                        bool keepAlive = lastSent == 0 || Stopwatch.GetElapsedTime(lastSent).TotalMilliseconds >= 1000;
                                        if (!isPaused || changed || keepAlive)
                                        {
                                            messages.Writer.TryWrite(new("state", time, vout,
                                                Statistics: new(null, null, dropped is long count ? (int)Math.Min(int.MaxValue, count) : null, command.Software)));
                                            lastTime = time;
                                            lastVout = vout;
                                            lastDropped = dropped;
                                            lastSent = Stopwatch.GetTimestamp();
                                        }
                                        await pulseWake.WaitAsync(isPaused ? 750 : 16, cancellation.Token);
                                    }
                                }
                                catch (OperationCanceledException) { }
                            });
                            bool openedAtEnd = false;
                            try { await video.OpenAsync(command.File!, command.Time / 1000d, cancellation.Token); }
                            catch (EndOfStreamException) { openedAtEnd = true; }
                            var overlayWatch = Stopwatch.StartNew();
                            overlay?.Dispose();
                            overlay = await VideoOverlayCompatibility.CreateAsync(VideoOverlayCompatibility.NvidiaHookLoaded);
                            string overlayStatus = JsonSerializer.Serialize(new { requested = overlay.Requested, active = overlay.Active,
                                hresult = overlay.HResult, error = overlay.Error, threadId = overlay.ThreadId,
                                initializationMs = overlayWatch.Elapsed.TotalMilliseconds });
                            messages.Writer.TryWrite(new("overlay-compatibility", Details: overlayStatus));
                            if (traceWriter is not null) await traceWriter.WriteLineAsync(JsonSerializer.Serialize(new
                                { utc = DateTime.UtcNow, stage = "overlay-compatibility", details = overlayStatus }));
                            VideoProbeProof? validation = command.AllowDamaged ? null : VideoProbeCache.Create(command.File!, command.Time / 1000d, before, VideoProbeCache.ReadIdentity(command.File!));
                            if (traceWriter is not null) await traceWriter.WriteLineAsync(JsonSerializer.Serialize(new { utc = DateTime.UtcNow, stage = "open-stages", probeMs, probeCached, mpvMs = Stopwatch.GetElapsedTime(openStamp).TotalMilliseconds - probeMs }));
                            Volatile.Write(ref ready, 1);
                            messages.Writer.TryWrite(new("opened", Validation: validation));
                            messages.Writer.TryWrite(new("playing", (long)(video.PositionSeconds * 1000), 1));
                            if (openedAtEnd)
                            {
                                Interlocked.Exchange(ref endedSent, 1);
                                messages.Writer.TryWrite(new("ended"));
                            }
                            WakePulse();
                            break;
                        case "pause":
                            if (video is not null)
                            {
                                await video.PauseAsync(command.Paused, cancellation.Token);
                                Volatile.Write(ref pausedState, command.Paused ? 1 : 0);
                                clock.SetActive(!command.Paused);
                                if (!command.Paused) Volatile.Write(ref endedSent, 0);
                                WakePulse();
                            }
                            break;
                        case "seek":
                            if (video is not null)
                            {
                                Volatile.Write(ref pausedState, 1);
                                clock.SetActive(false);
                                await video.PauseAsync(true, cancellation.Token);
                                await video.SeekAsync(command.Time / 1000d, cancellation.Token);
                                Volatile.Write(ref endedSent, 0);
                                WakePulse();
                            }
                            break;
                        case "snapshot":
                            if (video is not null) await video.SaveFrameAsync(command.File!, cancellation.Token);
                            break;
                        case "close": return;
                    }
                }
                catch (EndOfStreamException)
                {
                    Volatile.Write(ref pausedState, 1);
                    clock.SetActive(false);
                    Interlocked.Exchange(ref endedSent, 1);
                    messages.Writer.TryWrite(new("ended"));
                    WakePulse();
                }
                if (command.Id != 0) messages.Writer.TryWrite(new("ready", (long)((video?.PositionSeconds ?? 0) * 1000), 1, Id: command.Id));
                if (traceWriter is not null) await traceWriter.WriteLineAsync(JsonSerializer.Serialize(new { utc = DateTime.UtcNow, stage = "completed", command.Kind, command.Id, video?.PositionSeconds, video?.ReadyEvidence }));
            }
        }
        catch (Exception error)
        {
            messages.Writer.TryWrite(new("error", Error: error is InvalidDataException or FileNotFoundException ? error.Message : Localization.Text("Message.TheVideoPlayerCouldNotCompleteTheActionTryAnotherPositionOrRestar"),
                Details: error.ToString(), DamageConfirmed: error is InvalidDataException));
        }
        finally
        {
            if (traceWriter is not null) await traceWriter.WriteLineAsync(JsonSerializer.Serialize(new { utc = DateTime.UtcNow, stage = "close-pulse" }));
            cancellation.Cancel();
            if (pulse is not null) await pulse;
            if (traceWriter is not null) await traceWriter.WriteLineAsync(JsonSerializer.Serialize(new { utc = DateTime.UtcNow, stage = "close-output" }));
            messages.Writer.TryComplete(); await output;
            if (traceWriter is not null) await traceWriter.WriteLineAsync(JsonSerializer.Serialize(new { utc = DateTime.UtcNow, stage = "close-native" }));
            // Зависание нативного освобождения ограничивается watchdog родителя.
            try { if (video is not null) await video.DisposeAsync(); }
            finally { overlay?.Dispose(); }
            if (traceWriter is not null) await traceWriter.WriteLineAsync(JsonSerializer.Serialize(new { utc = DateTime.UtcNow, stage = "closed" }));
        }
    }
    private static async Task ExitWithParentAsync(int id)
    {
        try { using Process parent = Process.GetProcessById(id); await parent.WaitForExitAsync().ConfigureAwait(false); }
        catch (Exception error) when (error is ArgumentException or InvalidOperationException or Win32Exception) { }
        var watchdog = new Thread(() =>
        {
            Thread.Sleep(1500);
            TerminateProcess(GetCurrentProcess(), 0);
        }) { IsBackground = true, Name = "Rewind video worker exit watchdog" };
        watchdog.Start();
        Environment.Exit(0);
    }
    [DllImport("kernel32.dll")] private static extern uint SetErrorMode(uint mode);
    [DllImport("kernel32.dll")] private static extern nint GetCurrentProcess();
    [DllImport("kernel32.dll", SetLastError = true)] [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool TerminateProcess(nint process, uint exitCode);
}
