using System.ComponentModel;
using System.IO;
using System.Diagnostics;
using System.Runtime.InteropServices;
using NAudio.Wave;
using NAudio.CoreAudioApi;

namespace Rewind.Preview;

internal sealed class SystemAudioPipe : IAsyncDisposable
{
    private sealed class Source(string name)
    {
        public readonly object Gate = new();
        public readonly AudioTimelineBuffer Buffer = new();
        public readonly string Name = name;
        public WasapiRecorder? Recorder;
        public Func<string> Device = () => Localization.Text("Message.Connecting");
        public Func<string>? Warning, Failure;
        public readonly AudioLevelEnvelope Level = new();
        public long Packets, SignalPackets;
        public long Discontinuities, Attachments;
        public long LastLoss;
        public long EmptyCallbacks, TimestampFallbacks, ClockCorrections;
        public double PacketAge, MaxPacketAge, ClockOffset;
    }
    private readonly Source[] _sources = [new("system"), new("discord"), new("microphone")];
    private readonly CaptureSettings _settings;
    private readonly uint? _applicationOverride;
    private readonly long _epochQpc100ns;
    private readonly Action<ReadOnlySpan<float>, int, long>? _onAudioPcm;
    private readonly bool _meterOnly;
    private readonly CancellationTokenSource _cancel = new();
    private readonly Task _writer, _routing;
    private int _disposed;
    private string? _error;
    private Process? _silentAnchor;
    private readonly object _metricsGate = new();
    private long _writeStarted, _writtenFrames, _writes, _pipeWaitEvents, _wakeDelayEvents;
    private double _maxPipeWait, _maxWakeDelay;
    public string? Error => Volatile.Read(ref _error);
    public string[] Sources { get; }
    public AudioSourceStatus[] Status => _sources.Where(source => Sources.Contains(source.Name)).Select(source =>
    {
        lock (source.Gate) return new AudioSourceStatus(source.Name, source.Device(),
            source.Level.Read(ClockNow()), source.Warning?.Invoke() ?? source.Failure?.Invoke() ??
                (source.LastLoss != 0 && Stopwatch.GetElapsedTime(source.LastLoss).TotalSeconds < 5
                    ? Localization.Text("Message.BriefAudioGapRecordingContinues") : null),
            source.Recorder is not null && source.Failure is null, source.Packets, source.SignalPackets,
            source.Buffer.Metrics, source.Discontinuities, Math.Max(0, source.Attachments - 1),
            new(source.PacketAge, source.MaxPacketAge, source.ClockOffset, Interlocked.Read(ref source.EmptyCallbacks), source.TimestampFallbacks, source.ClockCorrections));
    }).ToArray();

    public AudioCaptureDiagnostics Diagnostics
    {
        get
        {
            AudioTransportMetrics transport;
            lock (_metricsGate)
            {
                double pending = _writeStarted == 0 ? 0 : Stopwatch.GetElapsedTime(_writeStarted).TotalMilliseconds;
                transport = new(_writtenFrames, _writes, pending,
                    Math.Max(_maxPipeWait, pending), _pipeWaitEvents, _maxWakeDelay, _wakeDelayEvents);
            }
            return new(transport, Status);
        }
    }

    private static TimeSpan ClockNow() => TimeSpan.FromSeconds(Stopwatch.GetTimestamp() / (double)Stopwatch.Frequency);

    public SystemAudioPipe(CaptureSettings settings, Action<ReadOnlySpan<float>, int, long> onAudioPcm, uint? applicationOverride = null, long? epochQpc100ns = null)
        : this(settings, onAudioPcm ?? throw new ArgumentNullException(nameof(onAudioPcm)), applicationOverride, meterOnly: false, epochQpc100ns)
    {
    }

    public SystemAudioPipe(CaptureSettings settings, uint? applicationOverride = null, bool meterOnly = true, long? epochQpc100ns = null)
        : this(settings, onAudioPcm: null, applicationOverride, meterOnly ? true : throw new ArgumentException("A PCM callback is required when meterOnly is false.", nameof(meterOnly)), epochQpc100ns)
    {
    }

    private SystemAudioPipe(CaptureSettings settings, Action<ReadOnlySpan<float>, int, long>? onAudioPcm, uint? applicationOverride, bool meterOnly, long? epochQpc100ns)
    {
        _settings = settings;
        _onAudioPcm = onAudioPcm;
        _applicationOverride = applicationOverride;
        _epochQpc100ns = epochQpc100ns ?? (long)(Stopwatch.GetTimestamp() * (10_000_000.0 / Stopwatch.Frequency));
        _meterOnly = meterOnly;
        Sources = new[] { settings.CaptureSystemAudio ? "system" : null,
            settings.SeparateDiscord ? "discord" : null,
            settings.CaptureMicrophone ? "microphone" : null }.OfType<string>().ToArray();
        _routing = Task.Run(RouteAsync);
        _writer = meterOnly ? Task.CompletedTask : Task.Run(WriteAsync);
    }

    private static readonly TimeSpan WasapiOperationTimeout = TimeSpan.FromSeconds(5);

    private static WasapiRecorderBuilder Builder() => new WasapiRecorderBuilder()
        .WithFormat(WaveFormat.CreateIeeeFloatWaveFormat(48000, 2)).WithBufferLength(20).WithMmcssThreadPriority("Audio");

    private async Task<WasapiRecorder> BuildRecorderAsync(WasapiRecorderBuilder builder)
    {
        Task<WasapiRecorder> buildTask = builder.BuildAsync();
        bool received = false;
        try
        {
            WasapiRecorder recorder = await buildTask.WaitAsync(WasapiOperationTimeout, _cancel.Token).ConfigureAwait(false);
            received = true;
            if (_cancel.IsCancellationRequested)
            {
                await DisposeRecorderSafeAsync(recorder, CancellationToken.None).ConfigureAwait(false);
                _cancel.Token.ThrowIfCancellationRequested();
            }
            return recorder;
        }
        catch
        {
            if (!received)
            {
                _ = buildTask.ContinueWith(static completed =>
                {
                    if (completed.IsCompletedSuccessfully)
                        _ = DisposeRecorderSafeAsync(completed.Result, CancellationToken.None);
                    else
                        _ = completed.Exception;
                }, CancellationToken.None, TaskContinuationOptions.ExecuteSynchronously, TaskScheduler.Default);
            }
            throw;
        }
    }

    private static async Task DisposeRecorderSafeAsync(WasapiRecorder recorder, CancellationToken cancellation)
    {
        Task? disposeTask = null;
        try
        {
            ValueTask disposing = recorder.DisposeAsync();
            if (disposing.IsCompletedSuccessfully) return;
            disposeTask = disposing.AsTask();
            await disposeTask.WaitAsync(WasapiOperationTimeout, cancellation).ConfigureAwait(false);
        }
        catch (Exception error) when (error is TimeoutException or OperationCanceledException)
        {
            if (disposeTask is not null)
            {
                _ = disposeTask.ContinueWith(static completed => _ = completed.Exception,
                    CancellationToken.None, TaskContinuationOptions.OnlyOnFaulted | TaskContinuationOptions.ExecuteSynchronously, TaskScheduler.Default);
            }
        }
        catch (Exception error) when (error is COMException or InvalidOperationException or ObjectDisposedException or Win32Exception)
        {
        }
    }

    private static bool NeedsReconnect(Source source)
    {
        lock (source.Gate) return source.Recorder is null || source.Failure is not null;
    }

    private static bool HasRecorder(Source source)
    {
        lock (source.Gate) return source.Recorder is not null;
    }

    private bool IsAnchorMissingOrExited()
    {
        Process? anchor = _silentAnchor;
        if (anchor is null) return true;
        try { return anchor.HasExited; }
        catch (Exception error) when (error is InvalidOperationException or Win32Exception or ObjectDisposedException) { return true; }
    }

    private async Task CloseSilentAnchorAsync()
    {
        Process? anchor = Interlocked.Exchange(ref _silentAnchor, null);
        if (anchor is null) return;
        try
        {
            bool exited;
            try { exited = anchor.HasExited; }
            catch (Exception error) when (error is InvalidOperationException or Win32Exception or ObjectDisposedException) { exited = true; }
            if (!exited)
            {
                try { anchor.StandardInput.Close(); }
                catch (Exception error) when (error is IOException or ObjectDisposedException or InvalidOperationException) { }
                using var timeout = new CancellationTokenSource(TimeSpan.FromSeconds(2));
                try { await anchor.WaitForExitAsync(timeout.Token).ConfigureAwait(false); }
                catch (Exception error) when (error is OperationCanceledException or InvalidOperationException or Win32Exception or ObjectDisposedException)
                {
                    CaptureProcesses.TryKill(anchor);
                    try { await anchor.WaitForExitAsync().ConfigureAwait(false); }
                    catch (Exception exitError) when (exitError is InvalidOperationException or Win32Exception or ObjectDisposedException) { }
                }
            }
        }
        finally
        {
            anchor.Dispose();
        }
    }

    private async Task RouteAsync()
    {
        if ((_settings.CaptureSystemAudio || _settings.SeparateDiscord) && !OperatingSystem.IsWindowsVersionAtLeast(10, 0, 20348))
        {
            Interlocked.CompareExchange(ref _error, Localization.Text("Message.SeparatingAudioRequiresWindowsBuild20348OrLater"), null);
            return;
        }

        using var routeWake = new SemaphoreSlim(0, 1);
        int micDirty = _settings.CaptureMicrophone ? 1 : 0;
        void SignalWake(bool markMicDirty)
        {
            if (markMicDirty) Volatile.Write(ref micDirty, 1);
            try { if (routeWake.CurrentCount == 0) routeWake.Release(); }
            catch (Exception error) when (error is SemaphoreFullException or ObjectDisposedException) { }
        }

        MMDeviceEnumerator? notificationEnumerator = null;
        MMDeviceNotificationClient? notifications = null;
        if (_settings.CaptureMicrophone)
        {
            try
            {
                notificationEnumerator = new MMDeviceEnumerator();
                notifications = notificationEnumerator.CreateNotificationClient(useSynchronizationContext: false);
                notifications.DeviceStateChanged += (_, _) => SignalWake(markMicDirty: true);
                notifications.DeviceAdded += (_, _) => SignalWake(markMicDirty: true);
                notifications.DeviceRemoved += (_, _) => SignalWake(markMicDirty: true);
                notifications.DefaultDeviceChanged += (_, args) => { if (args.Flow == DataFlow.Capture) SignalWake(markMicDirty: true); };
            }
            catch (Exception error) when (error is COMException or InvalidOperationException or UnauthorizedAccessException)
            {
                notifications?.Dispose(); notifications = null;
                notificationEnumerator?.Dispose(); notificationEnumerator = null;
            }
        }

        uint? activeSystemExclude = null;
        bool systemReady = false;
        uint? activeDiscord = null;
        bool discordReady = false;
        string? activeMicrophone = null;
        long lastMicCheck = 0;

        try
        {
            while (!_cancel.IsCancellationRequested)
            {
                bool hasDisconnectedSource = false;
                if (_settings.CaptureSystemAudio || _settings.SeparateDiscord)
                {
                    uint? discord = null;
                    Func<string>? discordLookupWarning = null;
                    if (_settings.SeparateDiscord)
                    {
                        if (_applicationOverride is uint overridePid)
                        {
                            discord = overridePid;
                        }
                        else
                        {
                            try { discord = AudioDeviceCatalog.DiscordProcess(); }
                            catch (Exception error)
                            {
                                // Неоднозначность или сбой поиска Discord не должны отключать системный звук.
                                discord = null;
                                discordLookupWarning = () => Localization.Text("Message.DiscordIsNotConnected") + error.Message;
                            }
                        }
                    }

                    if (_settings.CaptureSystemAudio)
                    {
                        try
                        {
                            bool anchorNeeded = discord is null;
                            if (!systemReady || discord != activeSystemExclude || NeedsReconnect(_sources[0]) ||
                                (anchorNeeded && IsAnchorMissingOrExited()))
                            {
                                systemReady = false;
                                await ReleaseAsync(_sources[0], _cancel.Token).ConfigureAwait(false);
                                if (anchorNeeded && IsAnchorMissingOrExited())
                                {
                                    await CloseSilentAnchorAsync().ConfigureAwait(false);
                                    // Без Discord исключаем собственный беззвучный процесс, чтобы захват оставался независимым от устройств.
                                    _silentAnchor = CaptureProcesses.Start(Environment.ProcessPath!, ["--audio-anchor"]);
                                }
                                uint excluded = discord ?? (uint)_silentAnchor!.Id;
                                WasapiRecorder system = await BuildRecorderAsync(
                                    Builder().WithProcessLoopback(excluded, ProcessLoopbackMode.ExcludeTargetProcessTree)).ConfigureAwait(false);
                                Attach(_sources[0], system, () => Localization.Text(discord is null ? "Message.AllWindowsOutputs" : "Message.AllWindowsOutputsExcludingDiscord"),
                                    () => SignalWake(markMicDirty: false));
                                activeSystemExclude = discord;
                                systemReady = true;
                                if (discord is not null) await CloseSilentAnchorAsync().ConfigureAwait(false);
                            }
                        }
                        catch (OperationCanceledException) when (_cancel.IsCancellationRequested)
                        {
                            break;
                        }
                        catch (Exception error)
                        {
                            await ReleaseAsync(_sources[0], _cancel.Token).ConfigureAwait(false);
                            lock (_sources[0].Gate) _sources[0].Warning = () => Localization.Text("Message.NoSystemAudio") + error.Message;
                            systemReady = false;
                            hasDisconnectedSource = true;
                        }
                    }

                    if (_settings.SeparateDiscord)
                    {
                        try
                        {
                            if (discord is uint pid)
                            {
                                if (!discordReady || activeDiscord != pid || NeedsReconnect(_sources[1]))
                                {
                                    discordReady = false;
                                    await ReleaseAsync(_sources[1], _cancel.Token).ConfigureAwait(false);
                                    WasapiRecorder discordRecorder = await BuildRecorderAsync(
                                        Builder().WithProcessLoopback(pid, ProcessLoopbackMode.IncludeTargetProcessTree)).ConfigureAwait(false);
                                    Attach(_sources[1], discordRecorder, () => $"Discord · PID {pid}", () => SignalWake(markMicDirty: false));
                                    activeDiscord = pid;
                                    discordReady = true;
                                    await CloseSilentAnchorAsync().ConfigureAwait(false);
                                }
                            }
                            else
                            {
                                if (discordReady || activeDiscord is not null || HasRecorder(_sources[1]))
                                {
                                    await ReleaseAsync(_sources[1], _cancel.Token).ConfigureAwait(false);
                                    activeDiscord = null;
                                    discordReady = false;
                                }
                                lock (_sources[1].Gate)
                                {
                                    _sources[1].Device = () => discordLookupWarning is null ? Localization.Text("Message.DiscordIsNotRunning") : "Discord";
                                    _sources[1].Warning = discordLookupWarning;
                                }
                                if (discordLookupWarning is not null) hasDisconnectedSource = true;
                            }
                        }
                        catch (OperationCanceledException) when (_cancel.IsCancellationRequested)
                        {
                            break;
                        }
                        catch (Exception error)
                        {
                            await ReleaseAsync(_sources[1], _cancel.Token).ConfigureAwait(false);
                            lock (_sources[1].Gate) _sources[1].Warning = () => Localization.Text("Message.DiscordIsNotConnected") + error.Message;
                            activeDiscord = null;
                            discordReady = false;
                            hasDisconnectedSource = true;
                        }
                    }
                }

                if (_settings.CaptureMicrophone)
                {
                    Source source = _sources[2];
                    bool micNeedsReconnect = NeedsReconnect(source);
                    bool shouldCheckMic = Interlocked.Exchange(ref micDirty, 0) != 0 ||
                        micNeedsReconnect ||
                        lastMicCheck == 0 ||
                        Stopwatch.GetElapsedTime(lastMicCheck) >= TimeSpan.FromSeconds(notifications is not null ? 30 : 2);
                    if (shouldCheckMic)
                    {
                        lastMicCheck = Stopwatch.GetTimestamp();
                        try
                        {
                            var device = AudioDeviceCatalog.ResolveMicrophone(_settings.MicrophoneDeviceId);
                            if (micNeedsReconnect || activeMicrophone != device.Id)
                            {
                                await ReleaseAsync(source, _cancel.Token).ConfigureAwait(false);
                                using var enumerator = new MMDeviceEnumerator();
                                using MMDevice endpoint = enumerator.GetDevice(device.Id);
                                WasapiRecorder microphone = await BuildRecorderAsync(Builder().WithDevice(endpoint)).ConfigureAwait(false);
                                Attach(source, microphone, () => device.Name, () => SignalWake(markMicDirty: true));
                                activeMicrophone = device.Id;
                            }
                        }
                        catch (OperationCanceledException) when (_cancel.IsCancellationRequested)
                        {
                            break;
                        }
                        catch (Exception error)
                        {
                            await ReleaseAsync(source, _cancel.Token).ConfigureAwait(false);
                            lock (source.Gate) { source.Device = () => Localization.Text("Message.MicrophoneUnavailable"); source.Warning = () => error.Message; }
                            activeMicrophone = null;
                            hasDisconnectedSource = true;
                        }
                    }
                }

                int delayMs = hasDisconnectedSource ? 1500
                    : (_settings.SeparateDiscord && _applicationOverride is null) ? 2000
                    : notifications is not null ? 15000 : 2000;
                try { await routeWake.WaitAsync(delayMs, _cancel.Token).ConfigureAwait(false); }
                catch (OperationCanceledException) { break; }
            }
        }
        finally
        {
            notifications?.Dispose();
            notificationEnumerator?.Dispose();
            await Task.WhenAll(_sources.Select(source => ReleaseAsync(source, CancellationToken.None))).ConfigureAwait(false);
        }
    }

    private void Attach(Source source, WasapiRecorder recorder, Func<string> device, Action? onStopped = null)
    {
        lock (source.Gate) { source.Recorder = recorder; source.Device = device; source.Warning = null; source.Failure = null; source.Buffer.Clear(); source.Attachments++; }
        var timeline = new AudioPacketTimeline(_epochQpc100ns);
        recorder.DataAvailable += (bytes, flags, devicePosition, qpcPosition) =>
        {
            if (bytes.IsEmpty) { Interlocked.Increment(ref source.EmptyCallbacks); return; }
            lock (source.Gate)
            {
                if (_cancel.IsCancellationRequested || !ReferenceEquals(source.Recorder, recorder)) return;
                try
                {
                    bool silent = ((int)flags & 2) != 0;
                    if (!_meterOnly)
                    {
                        long lost = source.Buffer.DroppedFrames;
                        double packetQpc = (double)qpcPosition;
                        double nowQpc = Stopwatch.GetTimestamp() * (10_000_000.0 / Stopwatch.Frequency);
                        // При недостоверной метке используем время получения за вычетом длины пакета.
                        if (((int)flags & 4) != 0 || packetQpc <= 0 || Math.Abs(packetQpc - nowQpc) > 10_000_000)
                        {
                            packetQpc = nowQpc - bytes.Length / 8.0 / 48000 * 10_000_000;
                            source.TimestampFallbacks++;
                        }
                        long corrections = timeline.Corrections;
                        long firstFrame = timeline.Position((long)devicePosition, (long)packetQpc, bytes.Length / 8, ((int)flags & 1) != 0);
                        source.ClockCorrections += timeline.Corrections - corrections;
                        source.PacketAge = (nowQpc - packetQpc) / 10000;
                        source.MaxPacketAge = Math.Max(source.MaxPacketAge, source.PacketAge);
                        source.ClockOffset = firstFrame / 48.0 - (packetQpc - _epochQpc100ns) / 10000;
                        source.Buffer.Write(firstFrame, bytes, silent);
                        if (source.Buffer.DroppedFrames != lost) source.LastLoss = Stopwatch.GetTimestamp();
                    }
                    if (((int)flags & 1) != 0) source.Discontinuities++;
                    float peak = 0;
                    if (!silent) foreach (float sample in MemoryMarshal.Cast<byte, float>(bytes)) peak = Math.Max(peak, Math.Abs(sample));
                    source.Level.Observe(peak, ClockNow()); source.Packets++;
                    if (peak > 0) source.SignalPackets++;
                }
                catch (Exception error) { source.Failure = () => Localization.Text("Message.AudioBuffer") + error.Message; onStopped?.Invoke(); }
            }
        };
        recorder.RecordingStopped += (_, args) =>
        {
            bool failed = false;
            lock (source.Gate)
            {
                if (ReferenceEquals(source.Recorder, recorder))
                {
                    source.Failure = () => args.Exception?.Message ?? Localization.Text("Message.SourceStopped");
                    failed = true;
                }
            }
            if (failed) onStopped?.Invoke();
        };
        recorder.StartRecording();
    }

    private static async Task ReleaseAsync(Source source, CancellationToken cancellation = default)
    {
        WasapiRecorder? recorder;
        lock (source.Gate) { recorder = source.Recorder; source.Recorder = null; source.Buffer.Clear(); source.Level.Reset(); source.Failure = null; }
        if (recorder is not null) await DisposeRecorderSafeAsync(recorder, cancellation).ConfigureAwait(false);
    }

    private async Task WriteAsync()
    {
        try
        {
            long startedQpc = (long)(Stopwatch.GetTimestamp() * (10_000_000.0 / Stopwatch.Frequency));
            double initialMilliseconds = (startedQpc - _epochQpc100ns) / 10000.0;
            var clock = Stopwatch.StartNew();
            byte[][] blocks = [new byte[480 * 2 * 4], new byte[480 * 2 * 4], new byte[480 * 2 * 4]];
            float[] packet = new float[480 * 6];
            long frames = 0;
            // Один PCM-поток даёт трём дорожкам общую шкалу времени и ограниченный буфер.
            while (!_cancel.IsCancellationRequested)
            {
                // Запас 60 мс позволяет пакетам WASAPI прийти до чтения их позиции на общей шкале.
                double due = frames / 48.0 + 60;
                double elapsedMs = clock.Elapsed.TotalMilliseconds + initialMilliseconds;
                double wait = due - elapsedMs;
                if (wait > 0)
                {
                    await Task.Delay(TimeSpan.FromMilliseconds(wait), _cancel.Token).ConfigureAwait(false);
                    double late = Math.Max(0, clock.Elapsed.TotalMilliseconds + initialMilliseconds - due);
                    lock (_metricsGate) { _maxWakeDelay = Math.Max(_maxWakeDelay, late); if (late >= 100) _wakeDelayEvents++; }
                }
                else if (wait < -5000)
                {
                    // После выхода из сна (Modern Standby) не генерируем гигабайты тишины — пересинхронизируем шкалу и отмечаем разрыв.
                    double late = -wait;
                    long targetFrames = Math.Max(frames, (long)Math.Floor((elapsedMs - 60) * 48.0 / 480.0) * 480);
                    frames = targetFrames;
                    long lossStamp = Stopwatch.GetTimestamp();
                    for (int source = 0; source < 3; source++)
                    {
                        lock (_sources[source].Gate)
                        {
                            _sources[source].Buffer.ResetTo(frames);
                            _sources[source].Discontinuities++;
                            _sources[source].LastLoss = lossStamp;
                        }
                    }
                    lock (_metricsGate)
                    {
                        _maxWakeDelay = Math.Max(_maxWakeDelay, late);
                        _wakeDelayEvents++;
                    }
                }
                for (int source = 0; source < 3; source++)
                {
                    lock (_sources[source].Gate) _sources[source].Buffer.Read(frames, blocks[source]);
                }
                {
                    ReadOnlySpan<long> system = MemoryMarshal.Cast<byte, long>(blocks[0]);
                    ReadOnlySpan<long> discord = MemoryMarshal.Cast<byte, long>(blocks[1]);
                    ReadOnlySpan<long> microphone = MemoryMarshal.Cast<byte, long>(blocks[2]);
                    Span<long> output = MemoryMarshal.Cast<float, long>(packet.AsSpan());
                    for (int frame = 0; frame < 480; frame++)
                    {
                        output[frame * 3] = system[frame];
                        output[frame * 3 + 1] = discord[frame];
                        output[frame * 3 + 2] = microphone[frame];
                    }
                }
                long started = Stopwatch.GetTimestamp();
                lock (_metricsGate) _writeStarted = started;
                _onAudioPcm!(packet, 480, frames);
                double elapsed = Stopwatch.GetElapsedTime(started).TotalMilliseconds;
                lock (_metricsGate)
                {
                    _writeStarted = 0; _writes++; _writtenFrames += 480;
                    _maxPipeWait = Math.Max(_maxPipeWait, elapsed);
                    if (elapsed >= 100) _pipeWaitEvents++;
                }
                frames += 480;
            }
        }
        catch (Exception error) when (_cancel.IsCancellationRequested && error is OperationCanceledException or IOException or ObjectDisposedException) { }
        catch (Exception error) { Interlocked.CompareExchange(ref _error, Localization.Text("Message.AudioTransportError") + error.Message, null); }
        finally { lock (_metricsGate) _writeStarted = 0; }
    }

    public async ValueTask DisposeAsync()
    {
        if (Interlocked.Exchange(ref _disposed, 1) != 0) return;
        _cancel.Cancel();
        bool completed = false;
        try
        {
            await Task.WhenAll(_writer, _routing).WaitAsync(TimeSpan.FromSeconds(5)).ConfigureAwait(false);
            completed = true;
        }
        catch (TimeoutException) { }
        await CloseSilentAnchorAsync().ConfigureAwait(false);
        if (completed) _cancel.Dispose();
    }
}
