using System.Collections.Concurrent;
using System.ComponentModel;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.IO.Pipes;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.Json;

namespace Rewind.Preview;

internal sealed record VideoCodecCapability(string Codec, bool Supported, int MinWidth, int MinHeight, int MaxWidth, int MaxHeight);

// Через pipe проходят только сжатые пакеты с исходными временными метками.
internal sealed class NativeCaptureBridge : IAsyncDisposable
{
    private const long MaxLogBytes = 2 * 1024 * 1024;
    private static readonly TimeSpan RecoveryLimit = TimeSpan.FromMinutes(1);
    private static readonly Encoding Utf8NoBom = new UTF8Encoding(encoderShouldEmitUTF8Identifier: false);
    private static readonly ConcurrentDictionary<int, IReadOnlyList<VideoCodecCapability>> CodecCache = new();
    internal static IReadOnlyList<VideoCodecCapability> FallbackCodecs { get; } =
    [
        new("h264", true, 0, 0, MonitorRecordingProfile.MaxH264Dimension, MonitorRecordingProfile.MaxH264Dimension),
        new("hevc", false, 0, 0, 0, 0),
        new("av1", false, 0, 0, 0, 0),
    ];

    public static async Task<IReadOnlyList<VideoCodecCapability>> QueryCodecsAsync(int adapterIndex, CancellationToken cancellation = default)
    {
        string json = await CaptureProcesses.RunAsync(AppVersion.WorkerPath,
            ["--query-codecs", adapterIndex.ToString(CultureInfo.InvariantCulture)],
            TimeSpan.FromSeconds(5), cancellation: cancellation).ConfigureAwait(false);
        using JsonDocument document = JsonDocument.Parse(json);
        if (!document.RootElement.TryGetProperty("codecs", out JsonElement codecsElement) || codecsElement.ValueKind != JsonValueKind.Array)
            throw new InvalidDataException("Invalid codec capability response from capture worker.");
        var result = new List<VideoCodecCapability>();
        foreach (JsonElement entry in codecsElement.EnumerateArray())
        {
            if (!entry.TryGetProperty("codec", out JsonElement codecElement) || codecElement.GetString() is not string codec ||
                !entry.TryGetProperty("supported", out JsonElement supportedElement) ||
                supportedElement.ValueKind is not (JsonValueKind.True or JsonValueKind.False))
                throw new InvalidDataException("Invalid codec entry from capture worker.");
            int minWidth = entry.TryGetProperty("minWidth", out JsonElement minW) && minW.TryGetInt32(out int mw) ? mw : 0;
            int minHeight = entry.TryGetProperty("minHeight", out JsonElement minH) && minH.TryGetInt32(out int mh) ? mh : 0;
            int maxWidth = entry.TryGetProperty("maxWidth", out JsonElement maxW) && maxW.TryGetInt32(out int xw) ? xw : 0;
            int maxHeight = entry.TryGetProperty("maxHeight", out JsonElement maxH) && maxH.TryGetInt32(out int xh) ? xh : 0;
            result.Add(new(codec, supportedElement.GetBoolean(), minWidth, minHeight, maxWidth, maxHeight));
        }
        return result.Count > 0 ? result : throw new InvalidDataException("Empty codec capability list from capture worker.");
    }

    public static async Task<IReadOnlyList<VideoCodecCapability>> GetOrQueryCodecsAsync(int adapterIndex,
        Action<Exception>? onError = null, CancellationToken cancellation = default)
    {
        if (CodecCache.TryGetValue(adapterIndex, out IReadOnlyList<VideoCodecCapability>? cached))
            return cached;
        try
        {
            IReadOnlyList<VideoCodecCapability> probed = await QueryCodecsAsync(adapterIndex, cancellation).ConfigureAwait(false);
            CodecCache[adapterIndex] = probed;
            return probed;
        }
        catch (Exception error) when (error is InvalidOperationException or IOException or InvalidDataException or JsonException or Win32Exception or OperationCanceledException)
        {
            onError?.Invoke(error);
            return FallbackCodecs;
        }
    }

    public static IReadOnlyList<VideoCodecCapability> GetOrQueryCodecs(int adapterIndex, Action<Exception>? onError = null)
    {
        if (CodecCache.TryGetValue(adapterIndex, out IReadOnlyList<VideoCodecCapability>? cached))
            return cached;
        return Task.Run(() => GetOrQueryCodecsAsync(adapterIndex, onError)).GetAwaiter().GetResult();
    }
    private readonly NamedPipeServerStream? _pipe;
    private readonly Action<ReadOnlySpan<byte>, long, bool, MediaVideoCodec>? _onPacket;
    private readonly CancellationTokenSource _cancel = new();
    private readonly SemaphoreSlim _logGate = new(1, 1);
    private readonly Task _task;
    private readonly object _gate = new();
    private StreamWriter? _logWriter;
    private long _logBytes;
    private Process? _process;
    private volatile bool _stopping;
    private volatile bool _recovering;
    private CaptureMonitor _monitor;
    private string? _error, _logWarning;
    private readonly Action<string>? _diagnosticWarning;
    private int _disposed;
    private double _firstFrameSeconds = double.NaN;
    private long _duplicatedFrames;
    public string Path { get; }
    public string? Error => Volatile.Read(ref _error);
    public bool Recovering => _recovering;
    public CaptureMonitor Monitor => Volatile.Read(ref _monitor);
    public string? LogWarning => Volatile.Read(ref _logWarning);
    public double FirstFrameSeconds => Volatile.Read(ref _firstFrameSeconds);
    public long DuplicatedFrames => Interlocked.Read(ref _duplicatedFrames);

    public NativeCaptureBridge(CaptureMonitor monitor, MonitorRecordingProfile profile, long epoch, string log,
        Action<string>? diagnosticWarning = null, Func<IReadOnlyList<CaptureMonitor>>? readMonitors = null, string videoCodec = "h264")
    {
        if (videoCodec is not ("h264" or "hevc" or "av1"))
            throw new ArgumentException(Localization.Text("Message.InvalidVideoCodec"), nameof(videoCodec));
        _diagnosticWarning = diagnosticWarning;
        _monitor = monitor;
        readMonitors ??= MonitorCatalog.Read;
        string name = "rewind-video-capture-" + Guid.NewGuid().ToString("N");
        Path = @"\\.\pipe\" + name;
        _pipe = new NamedPipeServerStream(name, PipeDirection.Out, 1, PipeTransmissionMode.Byte, PipeOptions.Asynchronous, 4096, 1024 * 1024);
        _task = Task.Run(() => RunWorkerLoopAsync(monitor, profile, epoch, log, readMonitors, videoCodec));
    }

    public NativeCaptureBridge(CaptureMonitor monitor, MonitorRecordingProfile profile, long epoch, string log,
        Action<ReadOnlySpan<byte>, long, bool, MediaVideoCodec> onPacket,
        Action<string>? diagnosticWarning = null, Func<IReadOnlyList<CaptureMonitor>>? readMonitors = null, string videoCodec = "h264")
    {
        ArgumentNullException.ThrowIfNull(onPacket);
        if (videoCodec is not ("h264" or "hevc" or "av1"))
            throw new ArgumentException(Localization.Text("Message.InvalidVideoCodec"), nameof(videoCodec));
        _onPacket = onPacket;
        _diagnosticWarning = diagnosticWarning;
        _monitor = monitor;
        Path = string.Empty;
        readMonitors ??= MonitorCatalog.Read;
        _task = Task.Run(() => RunWorkerLoopAsync(monitor, profile, epoch, log, readMonitors, videoCodec));
    }

    private async Task RunWorkerLoopAsync(CaptureMonitor monitor, MonitorRecordingProfile profile, long epoch, string log,
        Func<IReadOnlyList<CaptureMonitor>> readMonitors, string videoCodec)
    {
        try
        {
            if (_pipe is not null)
                await _pipe.WaitForConnectionAsync(_cancel.Token);
            (int width, int height) = profile.OutputSize(monitor.Width, monitor.Height, videoCodec);
            CaptureMonitor current = monitor;
            Stopwatch? outage = null;
            int restarts = 0;
            while (!_stopping)
            {
                if (outage is not null)
                {
                    int delay = Math.Min(5000, 150 * (1 << Math.Min(restarts, 6)));
                    TimeSpan remaining = RecoveryLimit - outage.Elapsed;
                    if (remaining <= TimeSpan.FromMilliseconds(delay))
                    {
                        if (remaining > TimeSpan.Zero) await Task.Delay(remaining, _cancel.Token);
                        if (_stopping) break;
                        throw new IOException(Localization.Text("Message.CouldNotRecoverVideoCaptureFor") + monitor.Label + Localization.Text("Message.Details") + log);
                    }
                    await Task.Delay(delay, _cancel.Token);
                    if (_stopping) break;
                    await WriteLogAsync(log, $"restart={++restarts}");
                    // При переустановке драйвера порядковые номера DXGI могут измениться.
                    try
                    {
                        CaptureMonitor? match = readMonitors().SingleOrDefault(item =>
                            string.Equals(item.Identity, monitor.Identity, StringComparison.OrdinalIgnoreCase));
                        if (match is null) { await WriteLogAsync(log, "monitor-not-found: " + monitor.Label); continue; }
                        current = match;
                    }
                    catch (Exception error) when (error is ExternalException or InvalidOperationException)
                    { await WriteLogAsync(log, "monitor-discovery-error: " + error.Message); continue; }
                }
                long launched = Stopwatch.GetTimestamp();
                using Process process = CaptureProcesses.Start(AppVersion.WorkerPath,
                    [current.AdapterIndex.ToString(CultureInfo.InvariantCulture), current.OutputIndex.ToString(CultureInfo.InvariantCulture),
                    profile.Fps.ToString(CultureInfo.InvariantCulture), width.ToString(CultureInfo.InvariantCulture), height.ToString(CultureInfo.InvariantCulture),
                    Environment.ProcessId.ToString(CultureInfo.InvariantCulture), epoch.ToString(CultureInfo.InvariantCulture), videoCodec]);
                lock (_gate)
                {
                    _process = process;
                    if (_stopping) TryCloseInput(process);
                }
                await WriteLogAsync(log, JsonSerializer.Serialize(new { @event = "worker-started", utc = DateTimeOffset.UtcNow, pid = process.Id, epochQpc100ns = epoch, codec = videoCodec }));
                Task errors = ReadErrorsAsync(process, log);
                try
                {
                    Stream video = process.StandardOutput.BaseStream;
                    if (_onPacket is not null)
                    {
                        var reader = new VideoPacketReader();
                        bool streamActive = true;
                        if (outage is not null)
                        {
                            var keyframe = await ResumePacketStreamAsync(process, reader, video, current, RecoveryLimit - outage.Elapsed, log);
                            if (keyframe is { } firstPacket)
                                _onPacket(firstPacket.Payload.Span, firstPacket.Pts100ns, firstPacket.IsKeyframe, firstPacket.Codec);
                            else
                                streamActive = false;
                        }
                        if (streamActive)
                            await PumpPacketStreamAsync(process, reader, video, _onPacket, log);
                        else
                            CaptureProcesses.TryKill(process);
                    }
                    else
                    {
                        if (outage is null || await ResumePipeAsync(process, video, current, RecoveryLimit - outage.Elapsed))
                            await video.CopyToAsync(_pipe!, 256 * 1024, _cancel.Token);
                        else
                            CaptureProcesses.TryKill(process);
                    }
                    await process.WaitForExitAsync(_cancel.Token);
                    await errors;
                }
                finally
                {
                    lock (_gate) _process = null;
                    CaptureProcesses.TryKill(process);
                    try { await process.WaitForExitAsync(); }
                    catch (Exception exitError) when (exitError is Win32Exception or InvalidOperationException or ObjectDisposedException) { }
                    try { await errors; }
                    catch (Exception) { }
                }
                if (_stopping) break;
                if (outage is null || !_recovering && Stopwatch.GetElapsedTime(launched) >= TimeSpan.FromSeconds(10))
                { outage = Stopwatch.StartNew(); restarts = 0; }
                _recovering = true;
                await WriteLogAsync(log, JsonSerializer.Serialize(new { @event = "worker-exited", utc = DateTimeOffset.UtcNow, pid = process.Id, exitCode = process.ExitCode, restarts }));
            }
        }
        catch (Exception error) when (_stopping && error is OperationCanceledException or IOException or ObjectDisposedException) { }
        catch (Exception error)
        {
            await WriteLogAsync(log, JsonSerializer.Serialize(new { @event = "bridge-failed", utc = DateTimeOffset.UtcNow, error = error.ToString() }));
            Volatile.Write(ref _error, Localization.Text("Message.VideoCaptureError") + error.Message);
        }
        finally
        {
            await CloseLogWriterAsync();
            _pipe?.Dispose();
        }
    }

    private static void TryCloseInput(Process? process)
    {
        if (process is null) return;
        try { process.StandardInput.Close(); }
        catch (Exception error) when (error is IOException or ObjectDisposedException or InvalidOperationException) { }
    }

    private async Task<bool> ResumePipeAsync(Process process, Stream video, CaptureMonitor monitor, TimeSpan remaining)
    {
        if (remaining <= TimeSpan.Zero) return false;
        byte[] first = new byte[188 * 32];
        Task<int> read = video.ReadAsync(first, _cancel.Token).AsTask();
        int bytes;
        try { bytes = await read.WaitAsync(TimeSpan.FromSeconds(Math.Min(8, remaining.TotalSeconds)), _cancel.Token); }
        catch (TimeoutException)
        {
            // Чтение stdout может ждать драйвер. Завершение worker разблокирует его даже без отмены I/O.
            CaptureProcesses.TryKill(process);
            try { await read; }
            catch (Exception error) when (error is IOException or ObjectDisposedException || (error is OperationCanceledException && _cancel.IsCancellationRequested)) { }
            return false;
        }
        catch (IOException)
        {
            return false;
        }
        if (bytes == 0) return false;
        await _pipe!.WriteAsync(first.AsMemory(0, bytes), _cancel.Token);
        Volatile.Write(ref _monitor, monitor);
        _recovering = false;
        return true;
    }

    private Task<bool> PumpPacketStreamAsync(
        Process process,
        VideoPacketReader reader,
        Stream video,
        Action<ReadOnlySpan<byte>, long, bool, MediaVideoCodec> onPacket,
        string log) =>
        VideoPacketReader.PumpAsync(
            reader,
            video,
            onPacket,
            terminateWorker: () => CaptureProcesses.TryKill(process),
            onStreamError: error => _stopping
                ? Task.CompletedTask
                : WriteLogAsync(log, JsonSerializer.Serialize(new { @event = "packet-stream-error", utc = DateTimeOffset.UtcNow, error = error.Message })),
            cancellationToken: _cancel.Token);

    private Task<(ReadOnlyMemory<byte> Payload, long Pts100ns, bool IsKeyframe, MediaVideoCodec Codec)?> ResumePacketStreamAsync(
        Process process,
        VideoPacketReader reader,
        Stream video,
        CaptureMonitor monitor,
        TimeSpan remaining,
        string log)
    {
        TimeSpan timeout = remaining <= TimeSpan.Zero
            ? TimeSpan.Zero
            : TimeSpan.FromSeconds(Math.Min(8, remaining.TotalSeconds));
        return VideoPacketReader.ResumeToKeyframeAsync(
            reader,
            video,
            timeout,
            terminateWorker: () => CaptureProcesses.TryKill(process),
            onKeyframe: () =>
            {
                Volatile.Write(ref _monitor, monitor);
                _recovering = false;
            },
            onStreamError: error =>
                WriteLogAsync(log, JsonSerializer.Serialize(new { @event = "packet-resume-error", utc = DateTimeOffset.UtcNow, error = error.Message })),
            cancellationToken: _cancel.Token);
    }

    private async Task ReadErrorsAsync(Process process, string log)
    {
        long lastWorkerSkipped = 0;
        while (await process.StandardError.ReadLineAsync() is string line)
        {
            if (line.StartsWith("{\"capture\":\"started\"", StringComparison.Ordinal) && double.IsNaN(FirstFrameSeconds))
            {
                try
                {
                    using JsonDocument started = JsonDocument.Parse(line);
                    if (started.RootElement.TryGetProperty("seconds", out JsonElement secondsElement) && secondsElement.TryGetDouble(out double seconds))
                        Volatile.Write(ref _firstFrameSeconds, seconds);
                }
                catch (JsonException) { }
            }
            else
            {
                VideoPacketReader.TryRecordSkippedFrames(line, ref lastWorkerSkipped, ref _duplicatedFrames);
            }
            if (line.Length > 2000) line = line[..2000];
            if (line.StartsWith("capture-error:", StringComparison.Ordinal))
                await WriteLogAsync(log, JsonSerializer.Serialize(new { @event = "worker-error", utc = DateTimeOffset.UtcNow, pid = process.Id, message = line }));
            await WriteLogAsync(log, line);
        }
    }

    private async Task WriteLogAsync(string log, string line)
    {
        // Даже при отказе диска продолжаем дренировать stderr, иначе worker блокируется на fprintf.
        await _logGate.WaitAsync().ConfigureAwait(false);
        try
        {
            int lineBytes = Utf8NoBom.GetByteCount(line) + 1;
            if (_logWriter is not null && _logBytes + lineBytes > MaxLogBytes)
            {
                _logWriter.Dispose();
                _logWriter = null;
                _logBytes = 0;
                File.Move(log, log + ".previous", overwrite: true);
            }
            if (_logWriter is null)
            {
                if (File.Exists(log) && new FileInfo(log).Length > MaxLogBytes)
                    File.Move(log, log + ".previous", overwrite: true);
                var stream = new FileStream(log, FileMode.Append, FileAccess.Write, FileShare.ReadWrite | FileShare.Delete, 4096, useAsync: true);
                _logBytes = stream.Length;
                _logWriter = new StreamWriter(stream, Utf8NoBom) { AutoFlush = true, NewLine = "\n" };
            }
            await _logWriter.WriteLineAsync(line).ConfigureAwait(false);
            _logBytes += lineBytes;
        }
        catch (Exception error) when (error is IOException or UnauthorizedAccessException)
        {
            _logWriter?.Dispose();
            _logWriter = null;
            _logBytes = 0;
            string warning = Localization.Text("Message.CouldNotWriteVideoCaptureDiagnostics") + log + ": " + error.Message;
            if (Interlocked.CompareExchange(ref _logWarning, warning, null) is null)
                try { _diagnosticWarning?.Invoke(warning); }
                catch (Exception) { /* Ошибка уведомления тоже не должна останавливать видеопоток. */ }
        }
        finally
        {
            _logGate.Release();
        }
    }

    private async Task CloseLogWriterAsync()
    {
        await _logGate.WaitAsync().ConfigureAwait(false);
        try
        {
            _logWriter?.Dispose();
            _logWriter = null;
            _logBytes = 0;
        }
        finally
        {
            _logGate.Release();
        }
    }

    public async Task StopAsync()
    {
        _stopping = true;
        bool cancelUnstarted;
        lock (_gate)
        {
            TryCloseInput(_process);
            cancelUnstarted = _process is null && !_task.IsCompleted;
        }
        // До запуска worker нет кадров для сброса: сразу отменяем ожидание pipe.
        if (cancelUnstarted) _cancel.Cancel();
        try { await _task.WaitAsync(TimeSpan.FromSeconds(4)); }
        catch (TimeoutException)
        {
            _cancel.Cancel(); _pipe?.Dispose();
            Process? running;
            lock (_gate) running = _process;
            CaptureProcesses.TryKill(running);
            await _task;
        }
    }
    public async ValueTask DisposeAsync()
    {
        if (Interlocked.Exchange(ref _disposed, 1) != 0) return;
        await StopAsync();
        _logGate.Dispose();
        _cancel.Dispose();
    }
}
