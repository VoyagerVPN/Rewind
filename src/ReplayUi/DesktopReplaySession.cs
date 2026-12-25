using System.ComponentModel;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Runtime.InteropServices;
using System.Text.Json;
using System.Text.Encodings.Web;
using System.Text.RegularExpressions;
using System.Text.Unicode;
using Rewind.DiskBuffer;

namespace Rewind.Preview;

public sealed record ReplayStatus(bool Running, double AvailableSeconds, double LatestSeconds, long BufferBytes,
    long EncodedFrames, long DuplicatedFrames, int SavesInProgress, string? Error)
{
    public bool Recovering { get; init; }
}
public sealed record SavedReplay(string File, string Thumbnail, double Duration, int Width, int Height, double Fps,
    double RequestedEndSeconds, double RequestedSeconds, double ExtraLeadingSeconds, long Bytes, bool HasSystemAudio = false,
    string[]? AudioSources = null, string? MonitorDeviceName = null, string? EventId = null, string[]? RelatedFiles = null,
    string? ApplicationName = null, string? SessionId = null, DateTime? SessionStartedUtc = null, DateTime? SavedAtUtc = null);

public sealed partial class DesktopReplaySession : IAsyncDisposable
{
    private const int MaxPreservedEmergencyBuffers = 2;
    private static readonly JsonSerializerOptions AudioLogJson = new() { Encoder = JavaScriptEncoder.Create(UnicodeRanges.BasicLatin, UnicodeRanges.Cyrillic) };
    [GeneratedRegex(@"^\d{8}-\d{6}-[0-9a-f]{8}$", RegexOptions.CultureInvariant)]
    private static partial Regex SessionFolderRegex();

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool GetDiskFreeSpaceExW(string directoryName, out ulong freeBytesAvailable, out ulong totalBytes, out ulong totalFreeBytes);

    private readonly object _gate = new();
    private readonly CaptureSettings _settings;
    private readonly Process _capture;
    private readonly SystemAudioPipe? _audio;
    private readonly NativeCaptureBridge[] _native;
    private readonly string _videoCodec;
    private readonly long _epoch;
    private sealed class Track(CaptureSettings settings, CaptureMonitor monitor, MonitorRecordingProfile profile, string root)
    {
        public readonly object ManifestGate = new();
        public readonly CaptureMonitor Monitor = monitor;
        public readonly MonitorRecordingProfile Profile = profile;
        public readonly string Root = root;
        public readonly string Manifest = Path.Combine(root, "segments.csv");
        public readonly DiskReplayBuffer Buffer = new(root, TimeSpan.FromSeconds(settings.HistorySeconds + 10), continuousTimeline: true);
        public int LastSequence = -1;
        public DateTime LastManifestWriteUtc;
        public long LastManifestLength = -1;
        public double ClosedEnd;
    }
    private readonly Track[] _tracks;
    private readonly string _sessionRoot;
    private readonly long _maximumBufferBytes;
    private readonly Queue<string> _errors = new();
    private readonly List<Task> _saves = [];
    private readonly Task _outputReader;
    private readonly Task _errorReader;
    private readonly Task _watcher;
    private readonly SemaphoreSlim _stopGate = new(1);
    private volatile bool _stopRequested;
    private bool _stopped;
    private int _disposed;
    private string? _error;
    private double _mediaEnd;
    private double _closedEnd;
    private long _frames;
    private long _duplicates;
    private long _bufferBytes;
    private DateTime _lastAudioMetricsUtc;
    private long _lastAudioMetricEvents = -1;
    private string? _audioMetricsError;

    private DesktopReplaySession(CaptureSettings settings, IReadOnlyList<CaptureMonitor> monitors, string videoCodec, uint? applicationProcessId,
        Action<string>? diagnosticWarning, Func<IReadOnlyList<CaptureMonitor>>? readMonitors)
    {
        string ffmpeg = CaptureProcesses.Ffmpeg;
        _settings = settings;
        _videoCodec = videoCodec;
        string bufferRoot = Path.Combine(Path.GetFullPath(settings.StorageRoot), "Buffer");
        string id = DateTime.UtcNow.ToString("yyyyMMdd-HHmmss") + "-" + Guid.NewGuid().ToString("N")[..8];
        _sessionRoot = Path.Combine(bufferRoot, id);
        Directory.CreateDirectory(_sessionRoot);
        Directory.CreateDirectory(Path.Combine(settings.StorageRoot, "Clips"));
        CleanupOldSessionBuffers(bufferRoot, _sessionRoot);
        long free = GetAvailableFreeSpace(_sessionRoot);
        if (free < 1024L * 1024 * 1024) throw new IOException(Localization.Text("Message.LessThan1GibOfDiskSpaceIsAvailableForRecording"));
        _maximumBufferBytes = Math.Min(16L * 1024 * 1024 * 1024, free - 512L * 1024 * 1024);
        _tracks = settings.ResolveMonitorProfiles().Where(profile => profile.Enabled).Select((profile, index) =>
        {
            string root = Path.Combine(_sessionRoot, "screen-" + index); Directory.CreateDirectory(root);
            return new Track(settings, monitors.Single(monitor => profile.Identity is null ? monitor.DeviceName == profile.DeviceName : monitor.Identity == profile.Identity), profile, root);
        }).ToArray();
        long epoch = _epoch = (long)(Stopwatch.GetTimestamp() * (10_000_000.0 / Stopwatch.Frequency));
        SystemAudioPipe? audio = null;
        var bridges = new List<NativeCaptureBridge>(_tracks.Length);
        try
        {
            audio = settings.CaptureSystemAudio || settings.SeparateDiscord || settings.CaptureMicrophone
                ? new SystemAudioPipe(settings, applicationProcessId, epochQpc100ns: epoch) : null;
            for (int index = 0; index < _tracks.Length; index++)
            {
                Track track = _tracks[index];
                bridges.Add(new NativeCaptureBridge(track.Monitor, track.Profile, epoch,
                    Path.Combine(_sessionRoot, $"native-{index}.log"), diagnosticWarning, readMonitors, _videoCodec));
            }
            _audio = audio;
            _native = bridges.ToArray();
            var arguments = new List<string> { "-hide_banner", "-loglevel", "warning", "-nostats", "-stats_period", "0.25", "-progress", "pipe:1", "-copyts" };
            if (_audio is not null) arguments.AddRange(["-probesize", "32", "-analyzeduration", "1", "-f", "f32le", "-ar", "48000", "-ac", "6", "-channel_layout", "5.1", "-i", _audio.Path]);
            var filters = new List<string>();
            foreach (var (track, index) in _tracks.Select((track, index) => (track, index)))
            {
                // Ноль включает автоматический анализ FFmpeg до 7 с, переполняя PCM при тихом видеопотоке.
                arguments.AddRange(["-probesize", "4096", "-analyzeduration", "1", "-fpsprobesize", "0", "-f", "mpegts", "-i", _native[index].Path]);
            }
            if (_audio is not null)
            {
                string[] allSources = ["system", "discord", "microphone"];
                filters.Add("[0:a]asplit=" + (_audio.Sources.Length * _tracks.Length) + string.Concat(_tracks.SelectMany((_, index) => _audio.Sources.Select(source => $"[raw_{source}{index}]"))));
                foreach (int index in Enumerable.Range(0, _tracks.Length))
                foreach (string source in _audio.Sources)
                {
                    int channel = Array.IndexOf(allSources, source) * 2;
                    filters.Add($"[raw_{source}{index}]pan=stereo|c0=c{channel}|c1=c{channel + 1}[{source}{index}]");
                }
            }
            if (filters.Count > 0) arguments.AddRange(["-filter_complex", string.Join(';', filters)]);
            foreach (var (track, index) in _tracks.Select((track, index) => (track, index)))
            {
                arguments.AddRange([
                    "-map", $"{index + (_audio is null ? 0 : 1)}:v:0", "-c:v", "copy",
                ]);
                if (_audio is not null)
                {
                    foreach (var (source, audioIndex) in _audio.Sources.Select((source, audioIndex) => (source, audioIndex)))
                        arguments.AddRange(["-map", $"[{source}{index}]", $"-metadata:s:a:{audioIndex}", "title=" + source, $"-metadata:s:a:{audioIndex}", "handler_name=" + source]);
                    arguments.AddRange(["-c:a", "aac", "-b:a", "192k", "-ar", "48000"]);
                }
                else arguments.Add("-an");
                arguments.AddRange(ReplayExport.SegmentArguments(track.Root, track.Manifest, settings.HistorySeconds / 2 + 24));
            }
            _capture = CaptureProcesses.Start(ffmpeg, arguments);
        }
        catch
        {
            foreach (NativeCaptureBridge bridge in bridges)
                DisposeSyncBounded(bridge);
            if (audio is not null) DisposeSyncBounded(audio);
            _stopGate.Dispose();
            throw;
        }
        _outputReader = ReadProgressAsync();
        _errorReader = ReadErrorsAsync();
        _watcher = WatchAsync();
    }

    private static void DisposeSyncBounded(IAsyncDisposable disposable)
    {
        try { Task.Run(() => disposable.DisposeAsync().AsTask()).Wait(TimeSpan.FromSeconds(5)); }
        catch (Exception) { }
    }

    private static long GetAvailableFreeSpace(string directory)
    {
        if (!GetDiskFreeSpaceExW(directory, out ulong freeBytes, out _, out _))
            throw new Win32Exception(Marshal.GetLastWin32Error());
        return freeBytes > long.MaxValue ? long.MaxValue : (long)freeBytes;
    }

    private static void CleanupOldSessionBuffers(string bufferRoot, string currentSessionRoot)
    {
        if (!Directory.Exists(bufferRoot)) return;
        string currentFull = Path.GetFullPath(currentSessionRoot);
        var options = new EnumerationOptions { IgnoreInaccessible = true, AttributesToSkip = FileAttributes.ReparsePoint };
        var sessionDirectories = new List<string>();
        try
        {
            foreach (string directory in Directory.EnumerateDirectories(bufferRoot, "*", options))
            {
                string full = Path.GetFullPath(directory);
                if (string.Equals(full, currentFull, StringComparison.OrdinalIgnoreCase)) continue;
                string name = Path.GetFileName(full);
                if (!SessionFolderRegex().IsMatch(name)) continue;
                sessionDirectories.Add(full);
            }
        }
        catch (Exception error) when (error is IOException or UnauthorizedAccessException) { return; }

        // Имена начинаются с yyyyMMdd-HHmmss (UTC): обратная сортировка ставит свежие сессии первыми.
        sessionDirectories.Sort(static (a, b) => StringComparer.Ordinal.Compare(Path.GetFileName(b), Path.GetFileName(a)));
        int preservedEmergency = 0;
        foreach (string directory in sessionDirectories)
        {
            bool hasSegments;
            try
            {
                hasSegments = Directory.EnumerateFiles(directory, "part*." + ReplayExport.Extension,
                    new EnumerationOptions { RecurseSubdirectories = true, IgnoreInaccessible = true, AttributesToSkip = FileAttributes.ReparsePoint }).Any();
            }
            catch (Exception error) when (error is IOException or UnauthorizedAccessException) { continue; }

            if (hasSegments && preservedEmergency < MaxPreservedEmergencyBuffers)
            {
                preservedEmergency++;
                continue;
            }
            try { Directory.Delete(directory, recursive: true); }
            catch (Exception error) when (error is IOException or UnauthorizedAccessException) { }
        }
    }

    private bool IsCaptureExited()
    {
        try { return _capture.HasExited; }
        catch (Exception error) when (error is InvalidOperationException or Win32Exception or ObjectDisposedException) { return true; }
    }

    private async Task TryWriteQuitAsync()
    {
        try { await _capture.StandardInput.WriteLineAsync("q"); await _capture.StandardInput.FlushAsync(); }
        catch (Exception error) when (error is IOException or ObjectDisposedException or InvalidOperationException) { }
    }

    public static DesktopReplaySession Start(CaptureSettings settings, CaptureMonitor monitor, uint? applicationProcessId = null, Action<string>? diagnosticWarning = null)
    {
        settings.Validate();
        if (!settings.CaptureVideo) throw new ArgumentException(Localization.Text("Message.ScreenRecordingIsDisabledInSettings"));
        if (monitor.DeviceName != settings.MonitorDeviceName || settings.MonitorIdentity is string identity && monitor.Identity != identity)
            throw new ArgumentException(Localization.Text("Message.TheSelectedMonitorIsNoLongerConnected"));
        return Start(settings, new[] { monitor }, applicationProcessId, diagnosticWarning);
    }

    public static DesktopReplaySession Start(CaptureSettings settings, IReadOnlyList<CaptureMonitor> monitors, uint? applicationProcessId = null, Action<string>? diagnosticWarning = null) =>
        Start(settings, monitors, applicationProcessId, diagnosticWarning, null);

    internal static DesktopReplaySession Start(CaptureSettings settings, IReadOnlyList<CaptureMonitor> monitors, uint? applicationProcessId,
        Action<string>? diagnosticWarning, Func<IReadOnlyList<CaptureMonitor>>? readMonitors)
    {
        settings.Validate();
        MonitorRecordingProfile[] profiles = settings.ResolveMonitorProfiles().Where(profile => profile.Enabled).ToArray();
        if (profiles.Length == 0) throw new ArgumentException(Localization.Text("Message.NoScreensHaveRecordingEnabled"));
        CaptureMonitor[] selected = profiles.Select(profile => monitors.SingleOrDefault(monitor => profile.Identity is null ? monitor.DeviceName == profile.DeviceName : monitor.Identity == profile.Identity)
            ?? throw new ArgumentException(Localization.Text("Message.MonitorUnavailable") + profile.DeviceName)).ToArray();
        if (selected.Select(monitor => monitor.AdapterIndex).Distinct().Count() != 1)
            throw new ArgumentException(Localization.Text("Message.CurrentlyOnlyMonitorsConnectedToTheSameGraphicsCardAreSupported"));
        if (settings.VideoCodec == "av1")
            throw new NotSupportedException(Localization.Text("Message.VideoCodecAv1LegacyTransport"));
        bool hevcSupported = settings.VideoCodec == "auto" &&
            NativeCaptureBridge.GetOrQueryCodecs(selected[0].AdapterIndex)
                .Any(codec => string.Equals(codec.Codec, "hevc", StringComparison.OrdinalIgnoreCase) && codec.Supported);
        string resolvedCodec = CaptureSettings.ResolveVideoCodec(settings.VideoCodec, hevcSupported);
        return new DesktopReplaySession(settings, selected, resolvedCodec, applicationProcessId, diagnosticWarning, readMonitors);
    }

    public AudioSourceStatus[] AudioStatus => _audio?.Status ?? [];
    public AudioCaptureDiagnostics? AudioDiagnostics => _audio?.Diagnostics;
    public string AudioDiagnosticsFile => Path.Combine(_sessionRoot, "audio-metrics.jsonl");
    public string AudioSummaryFile => Path.Combine(_sessionRoot, "audio-summary.txt");
    public string? AudioDiagnosticsError => _audioMetricsError;
    internal nint[] RecordingMonitorHandles => _native.Select(native => (nint)native.Monitor.Handle).ToArray();

    private async Task RecordAudioMetricsAsync(bool force = false)
    {
        if (_audio is null) return;
        AudioCaptureDiagnostics metrics = _audio.Diagnostics;
        long events = metrics.Transport.PipeWaitEvents + metrics.Transport.WakeDelayEvents +
            metrics.Sources.Sum(source => source.Buffer is null ? 0 : source.Buffer.OverflowEvents + source.Buffer.LateFrames +
                source.Buffer.OverlappingFrames + source.Reconnects + (source.InputTiming?.ClockCorrections ?? 0));
        DateTime now = DateTime.UtcNow;
        TimeSpan elapsed = now - _lastAudioMetricsUtc;
        if (!force && (elapsed < TimeSpan.FromSeconds(1) || events == _lastAudioMetricEvents && elapsed < TimeSpan.FromSeconds(5))) return;
        try
        {
            // Два файла по 4 МиБ ограничивают размер журнала даже при суточной записи.
            if (File.Exists(AudioDiagnosticsFile) && new FileInfo(AudioDiagnosticsFile).Length >= 4 * 1024 * 1024)
                File.Move(AudioDiagnosticsFile, Path.Combine(_sessionRoot, "audio-metrics.previous.jsonl"), overwrite: true);
            string line = JsonSerializer.Serialize(new { utc = now, final = force, metrics }, AudioLogJson) + "\n";
            await File.AppendAllTextAsync(AudioDiagnosticsFile, line);
            await File.WriteAllTextAsync(AudioSummaryFile,
                Localization.Format("Format.AudioDiagnosticsTimestamp", DateTimeOffset.Now.ToString("yyyy-MM-dd HH:mm:ss zzz", CultureInfo.InvariantCulture)) +
                "\n" + metrics.Describe() + "\n");
            _audioMetricsError = null;
        }
        catch (Exception error) when (error is IOException or UnauthorizedAccessException)
        { _audioMetricsError = Localization.Text("Message.CouldNotWriteAudioDiagnostics") + error.Message; }
        _lastAudioMetricsUtc = now; _lastAudioMetricEvents = events;
    }

    public ReplayStatus Status
    {
        get
        {
            lock (_gate) return new ReplayStatus(!_stopped && !_stopRequested && _error is null && !IsCaptureExited(),
                Math.Max(0, Math.Min(_closedEnd - RecordingStartSeconds(_tracks), _settings.HistorySeconds)), _mediaEnd, _bufferBytes,
                _frames, _duplicates, _saves.Count(task => !task.IsCompleted), _error)
                { Recovering = !_stopped && !_stopRequested && _error is null && _native.Any(native => native.Recovering) };
        }
    }

    private double RecordingStartSeconds(IReadOnlyList<Track> tracks)
    {
        double first = 0;
        foreach (Track track in tracks)
        {
            double value = _native[Array.IndexOf(_tracks, track)].FirstFrameSeconds;
            if (double.IsFinite(value)) first = Math.Max(first, value);
        }
        return first;
    }

    public async Task<SavedReplay> SaveAsync(int? seconds = null) => (await SaveScreensAsync(seconds, [_tracks[0].Profile.DeviceName]))[0];

    public Task<SavedReplay[]> SaveScreensAsync(int? seconds = null, IReadOnlyCollection<string>? monitorNames = null, string applicationName = "Desktop", string? sessionId = null, DateTime? sessionStartedUtc = null, long? endTimestamp = null)
    {
        lock (_gate)
        {
            if (_stopRequested || _error is not null) throw new InvalidOperationException(_error ?? Localization.Text("Message.CaptureStopped"));
            if (_native.Any(native => native.Recovering)) throw new InvalidOperationException(Localization.Text("Message.SavingWillBeAvailableAfterVideoCaptureRecovers"));
            _saves.RemoveAll(task => task.IsCompleted);
            if (_saves.Count >= 2) throw new InvalidOperationException(Localization.Text("Message.TwoReplaysAreAlreadyBeingSaved"));
            double end = ReplayEnd(endTimestamp ?? Stopwatch.GetTimestamp());
            int requested = seconds ?? _settings.ReplaySeconds;
            if (requested < 1 || requested > _settings.HistorySeconds) throw new ArgumentException(Localization.Text("Message.TheReplayMustFitWithinTheHistory"));
            // Конец фиксируется сейчас. Ожидание закрытия сегмента не двигает момент события.
            Track[] tracks = SelectReplayTracks(monitorNames);
            double duration = Math.Min(requested, end - RecordingStartSeconds(tracks));
            if (duration < 1) throw new InvalidOperationException(Localization.Text("Message.ThereIsNotEnoughVideoForAReplayYet"));
            // Момент события фиксируется под блокировкой, упаковка и файловые операции идут вне UI.
            TimeSpan holdStart = TimeSpan.FromSeconds(Math.Max(0, end - duration));
            TimeSpan holdEnd = TimeSpan.FromSeconds(end);
            var holds = new IDisposable[tracks.Length];
            try
            {
                for (int index = 0; index < tracks.Length; index++)
                    holds[index] = tracks[index].Buffer.HoldRange(holdStart, holdEnd);
            }
            catch
            {
                foreach (IDisposable? hold in holds) hold?.Dispose();
                throw;
            }
            string application = ReplayFileName.ApplicationFolder(applicationName);
            DateTime requestedAt = DateTime.Now;
            Task<SavedReplay[]> save = Task.Run(() => SaveGroupAsync(tracks, holds, end, duration, application, requestedAt, sessionId, sessionStartedUtc));
            _saves.Add(save);
            return save;
        }
    }

    internal IDisposable[] HoldReplayHistory(long endTimestamp, int seconds, IReadOnlyCollection<string>? monitorNames)
    {
        lock (_gate)
        {
            if (_stopRequested || _error is not null) throw new InvalidOperationException(_error ?? Localization.Text("Message.CaptureStopped"));
            if (_native.Any(native => native.Recovering)) throw new InvalidOperationException(Localization.Text("Message.SavingWillBeAvailableAfterVideoCaptureRecovers"));
            Track[] tracks = SelectReplayTracks(monitorNames);
            double end = ReplayEnd(endTimestamp);
            double start = Math.Max(RecordingStartSeconds(tracks), end - seconds);
            if (end - start < 1) throw new InvalidOperationException(Localization.Text("Message.ThereIsNotEnoughVideoForAReplayYet"));
            return tracks.Select(track => track.Buffer.HoldRange(TimeSpan.FromSeconds(start), TimeSpan.FromSeconds(end))).ToArray();
        }
    }

    private double ReplayEnd(long timestamp) => Math.Max(0, timestamp / (double)Stopwatch.Frequency - _epoch / 10_000_000.0);

    private Track[] SelectReplayTracks(IReadOnlyCollection<string>? monitorNames)
    {
        Track[] tracks = _tracks.Where(track => monitorNames is null || monitorNames.Contains(track.Profile.DeviceName)).ToArray();
        if (tracks.Length == 0 || monitorNames is not null && tracks.Length != monitorNames.Distinct().Count())
            throw new ArgumentException(Localization.Text("Message.TheSelectedScreenIsNotBeingRecorded"));
        return tracks;
    }

    private async Task<SavedReplay[]> SaveGroupAsync(Track[] tracks, IDisposable[] holds, double end, double duration, string application, DateTime requestedAt, string? sessionId, DateTime? sessionStartedUtc)
    {
        string eventId = DateTime.UtcNow.ToString("yyyyMMdd-HHmmss-fff") + "-" + Guid.NewGuid().ToString("N")[..6];
        string destination = _settings.ResolveReplayFolder(application);
        try
        {
            Directory.CreateDirectory(destination);
        }
        catch
        {
            foreach (IDisposable hold in holds) hold.Dispose();
            throw;
        }
        SavedReplay[] saved = await Task.WhenAll(tracks.Select((track, index) => SaveCoreAsync(track, holds[index], end, duration, eventId, application, destination, requestedAt, tracks.Length > 1, sessionId, sessionStartedUtc)));
        string[] files = saved.Select(replay => replay.File).ToArray();
        for (int index = 0; index < saved.Length; index++)
        {
            saved[index] = saved[index] with { RelatedFiles = files };
        }
        return saved;
    }

    private async Task<SavedReplay> SaveCoreAsync(Track track, IDisposable hold, double end, double duration, string eventId, string application, string destination, DateTime requestedAt, bool multiple, string? sessionId, DateTime? sessionStartedUtc)
    {
        var timer = Stopwatch.StartNew();
        ReplayLease lease;
        try
        {
            while (true)
            {
                double closed;
                string? error;
                lock (_gate) { closed = track.ClosedEnd; error = _error; }
                if (closed >= end) break;
                if (error is not null) throw new IOException(error);
                if (_stopRequested && IsCaptureExited())
                {
                    RegisterClosedSegments(track);
                    lock (_gate) closed = track.ClosedEnd;
                    if (closed >= end) break;
                    throw new IOException(Localization.Text("Message.CaptureStopped"));
                }
                if (timer.Elapsed > TimeSpan.FromSeconds(8)) throw new TimeoutException(Localization.Text("Message.ACompletedReplaySegmentWasNotReceived"));
                await Task.Delay(50);
            }
            lease = track.Buffer.Reserve(TimeSpan.FromSeconds(end), TimeSpan.FromSeconds(duration));
        }
        finally
        {
            hold.Dispose();
        }
        using (lease)
        {
            string id = eventId + "-" + string.Concat(track.Profile.DeviceName.Where(char.IsLetterOrDigit));
            string screen = string.Concat(track.Profile.DeviceName.Where(char.IsLetterOrDigit));
            string partial = Path.Combine(destination, Guid.NewGuid().ToString("N") + ".partial.mp4");
            string? nameReservation = null;
            double start = lease.Segments[0].Start.TotalSeconds;
            double leading = end - duration - start;
            (int width, int height) = track.Profile.OutputSize(track.Monitor.Width, track.Monitor.Height, _videoCodec);
            var metadata = new SavedReplay("", "", 0, width, height, track.Profile.Fps, end, duration, leading, 0,
                _settings.CaptureSystemAudio, _audio?.Sources ?? [], track.Profile.DeviceName, eventId,
                ApplicationName: application, SessionId: sessionId, SessionStartedUtc: sessionStartedUtc?.ToUniversalTime(), SavedAtUtc: requestedAt.ToUniversalTime());
            try
            {
                double closeWaitMs = timer.Elapsed.TotalMilliseconds;
                ReplayExportDiagnostics export = await ReplayExport.ExportAsync(lease.Segments, partial,
                    new(ReplayMetadata.Comment(metadata), _audio?.Sources ?? [], track.Profile.Fps, end - start));
                double beforeProbeMs = timer.Elapsed.TotalMilliseconds;
                string json = await CaptureProcesses.RunAsync(CaptureProcesses.Ffprobe,
                    ["-v", "error", "-show_streams", "-show_format", "-of", "json", partial], TimeSpan.FromSeconds(15));
                double seconds, measuredFps;
                int probedWidth, probedHeight;
                try
                {
                    using JsonDocument probe = JsonDocument.Parse(json);
                    if (!probe.RootElement.TryGetProperty("streams", out JsonElement streamsElement) || streamsElement.ValueKind != JsonValueKind.Array)
                        throw new InvalidDataException(Localization.Text("Message.TheSavedFileHasAnInvalidFrameRate"));
                    JsonElement? videoElement = null;
                    int audioCount = 0;
                    foreach (JsonElement stream in streamsElement.EnumerateArray())
                    {
                        if (!stream.TryGetProperty("codec_type", out JsonElement codecType)) continue;
                        string? type = codecType.GetString();
                        if (type == "video") videoElement = stream;
                        else if (type == "audio") audioCount++;
                    }
                    if (videoElement is not JsonElement video)
                        throw new InvalidDataException(Localization.Text("Message.TheSavedFileHasAnInvalidFrameRate"));
                    if (audioCount != (_audio?.Sources.Length ?? 0))
                        throw new InvalidDataException(Localization.Text("Message.TheSavedReplayIsMissingExpectedAudioTracks"));
                    if (!probe.RootElement.TryGetProperty("format", out JsonElement formatElement) ||
                        !formatElement.TryGetProperty("duration", out JsonElement durationElement) ||
                        durationElement.GetString() is not string durationText ||
                        !double.TryParse(durationText, NumberStyles.Float, CultureInfo.InvariantCulture, out seconds))
                        throw new InvalidDataException(Localization.Text("Message.TheSavedReplayDurationDoesNotMatchTheRequestedDuration"));
                    // r_frame_rate — оценка общей сетки временных меток, а не число кадров в секунду.
                    // После миллисекундных MKV-сегментов 30 FPS иногда определяется как 120/1.
                    if (!video.TryGetProperty("avg_frame_rate", out JsonElement rateElement) ||
                        rateElement.GetString() is not string rateText)
                        throw new InvalidDataException(Localization.Text("Message.TheSavedFileHasAnInvalidFrameRate"));
                    string[] rate = rateText.Split('/');
                    if (rate.Length != 2 ||
                        !double.TryParse(rate[0], NumberStyles.Float, CultureInfo.InvariantCulture, out double rateNumerator) ||
                        !double.TryParse(rate[1], NumberStyles.Float, CultureInfo.InvariantCulture, out double rateDenominator) ||
                        rateDenominator <= 0)
                        throw new InvalidDataException(Localization.Text("Message.TheSavedFileHasAnInvalidFrameRate"));
                    measuredFps = rateNumerator / rateDenominator;
                    if (!video.TryGetProperty("width", out JsonElement widthElement) || !widthElement.TryGetInt32(out probedWidth) ||
                        !video.TryGetProperty("height", out JsonElement heightElement) || !heightElement.TryGetInt32(out probedHeight))
                        throw new InvalidDataException(Localization.Text("Message.TheSavedFileHasAnInvalidFrameRate"));
                }
                catch (JsonException error)
                {
                    throw new InvalidDataException(Localization.Text("Message.TheSavedFileHasAnInvalidFrameRate"), error);
                }
                // Просадка частоты не должна уничтожать пригодный повтор. Приёмка 120 FPS
                // отдельно проверяет номера кадров; здесь проверяется читаемость файла.
                if (!double.IsFinite(measuredFps) || measuredFps <= 0 || measuredFps > track.Profile.Fps * 1.1)
                    throw new InvalidDataException(Localization.Text("Message.TheSavedFileHasAnInvalidFrameRate"));
                double fps = measuredFps;
                if (seconds < duration - 0.1 || Math.Abs(seconds - (duration + leading)) > .25) throw new InvalidDataException(Localization.Text("Message.TheSavedReplayDurationDoesNotMatchTheRequestedDuration"));
                // Имя с размером формируется после экспорта; метаданные MP4 не содержат путь файла.
                long bytes = new FileInfo(partial).Length;
                string final = ReplayFileName.Reserve(destination, _settings.EffectiveFileNameFormat, application, requestedAt, duration, screen, multiple, bytes);
                nameReservation = Path.ChangeExtension(final, ".partial.mp4");
                File.Move(partial, final);
                var replay = metadata with { File = final, Duration = seconds, Width = probedWidth, Height = probedHeight,
                    Fps = fps, Bytes = bytes };
                await File.WriteAllTextAsync(Path.Combine(track.Root, "save-" + id + ".json"), JsonSerializer.Serialize(new
                    { closeWaitMs, export, probeMs = timer.Elapsed.TotalMilliseconds - beforeProbeMs, totalMs = timer.Elapsed.TotalMilliseconds,
                        segments = lease.Segments.Count, replay.Bytes, replay.Duration, replay.Fps }));
                return replay;
            }
            finally
            {
                try { if (File.Exists(partial)) File.Delete(partial); }
                catch (Exception error) when (error is IOException or UnauthorizedAccessException) { }
                try { if (nameReservation is not null && File.Exists(nameReservation)) File.Delete(nameReservation); }
                catch (Exception error) when (error is IOException or UnauthorizedAccessException) { }
            }
        }
    }

    private async Task ReadProgressAsync()
    {
        while (await _capture.StandardOutput.ReadLineAsync() is string line)
        {
            int separator = line.IndexOf('=');
            if (separator < 0 || !long.TryParse(line.AsSpan(separator + 1), out long value)) continue;
            lock (_gate)
            {
                if (line.StartsWith("out_time_us=", StringComparison.Ordinal)) _mediaEnd = Math.Max(_mediaEnd, value / 1_000_000.0);
                if (line.StartsWith("frame=", StringComparison.Ordinal)) _frames = value;
                if (line.StartsWith("dup_frames=", StringComparison.Ordinal)) _duplicates = value;
            }
        }
    }

    private async Task ReadErrorsAsync()
    {
        while (await _capture.StandardError.ReadLineAsync() is string line)
        {
            lock (_gate)
            {
                _errors.Enqueue($"[{DateTimeOffset.UtcNow:O}] " + (line.Length > 1000 ? line[^1000..] : line));
                while (_errors.Count > 200) _errors.Dequeue();
            }
        }
    }

    private async Task WatchAsync()
    {
        long lastDiskCheck = 0;
        try
        {
            do
            {
                await RecordAudioMetricsAsync();
                if (!_stopRequested && _native.FirstOrDefault(native => native.Error is not null)?.Error is string videoError) throw new IOException(videoError);
                if (!_stopRequested && _audio?.Error is string audioError)
                {
                    string detail; lock (_gate) detail = string.Join("\n", _errors.ToArray());
                    throw new IOException(audioError + "\n" + detail);
                }
                RegisterClosedSegments();
                long bytes = MeasureBufferBytes();
                lock (_gate) _bufferBytes = bytes;
                if (bytes > _maximumBufferBytes) throw new IOException(Localization.Text("Message.TheDiskBufferSafetyLimitWasReachedCaptureStopped"));
                if (lastDiskCheck == 0 || Stopwatch.GetElapsedTime(lastDiskCheck) >= TimeSpan.FromSeconds(2.5))
                {
                    lastDiskCheck = Stopwatch.GetTimestamp();
                    if (GetAvailableFreeSpace(_sessionRoot) < 512L * 1024 * 1024)
                        throw new IOException(Localization.Text("Message.LessThan512MibRemainsOnDiskCaptureStoppedSavedClipsWereNotDeleted"));
                }
                if (IsCaptureExited()) break;
                await Task.Delay(250);
            } while (true);
            await _capture.WaitForExitAsync();
            await Task.WhenAll(_outputReader, _errorReader);
            RegisterClosedSegments();
            if (!_stopRequested && _native.FirstOrDefault(native => native.Error is not null)?.Error is string finalVideoError)
                throw new IOException(finalVideoError);
            if (!_stopRequested || _capture.ExitCode != 0)
            {
                string detail; lock (_gate) detail = string.Join("\n", _errors.ToArray());
                throw new IOException(Localization.Text("Message.CaptureEnded") + detail);
            }
        }
        catch (Exception error)
        {
            lock (_gate)
            {
                _error = error.Message;
                _errors.Enqueue($"[{DateTimeOffset.UtcNow:O}] capture-failed: {error}");
            }
            bool killed = !IsCaptureExited();
            if (killed)
            {
                CaptureProcesses.TryKill(_capture);
                try { await _capture.WaitForExitAsync(); }
                catch (Exception exitError) when (exitError is Win32Exception or InvalidOperationException or ObjectDisposedException) { }
            }
            int exitCode = -1;
            try { exitCode = _capture.ExitCode; }
            catch (Exception codeError) when (codeError is Win32Exception or InvalidOperationException or ObjectDisposedException) { }
            string[] failureLog;
            lock (_gate)
            {
                _errors.Enqueue($"[{DateTimeOffset.UtcNow:O}] ffmpeg-exit={exitCode} killedByRewind={killed} stopRequested={_stopRequested}");
                failureLog = _errors.ToArray();
            }
            try { await File.WriteAllLinesAsync(Path.Combine(_sessionRoot, "capture.log"), failureLog); }
            catch (Exception logError) when (logError is IOException or UnauthorizedAccessException) { }
        }
    }

    private void RegisterClosedSegments()
    {
        foreach (Track track in _tracks) RegisterClosedSegments(track);
        lock (_gate) _closedEnd = _tracks.Min(track => track.ClosedEnd);
    }

    private void RegisterClosedSegments(Track track)
    {
        lock (track.ManifestGate)
        {
            var info = new FileInfo(track.Manifest);
            if (!info.Exists) return;
            DateTime writeUtc;
            long length;
            try
            {
                writeUtc = info.LastWriteTimeUtc;
                length = info.Length;
            }
            catch (Exception error) when (error is IOException or UnauthorizedAccessException) { return; }
            if (length == track.LastManifestLength && writeUtc == track.LastManifestWriteUtc) return;

            string text;
            try
            {
                using var file = new FileStream(track.Manifest, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete);
                using var reader = new StreamReader(file);
                text = reader.ReadToEnd();
            }
            catch (Exception error) when ((error is IOException io && (io.HResult & 0xFFFF) is 2 or 32 or 33) || error is UnauthorizedAccessException) { return; }
            string[] lines = text.Split('\n');
            foreach (string line in lines[..^1])
            {
                string[] values = line.TrimEnd('\r').Split(',');
                if (values.Length != 3) continue;
                string name = values[0].Trim('"');
                if (Path.GetFileName(name) != name || !name.StartsWith("part", StringComparison.Ordinal) ||
                    !int.TryParse(Path.GetFileNameWithoutExtension(name).AsSpan(4), out int sequence))
                    throw new InvalidDataException(Localization.Text("Message.InvalidSegmentList"));
                if (sequence <= track.LastSequence) continue;
                if (sequence != track.LastSequence + 1) throw new InvalidDataException(Localization.Text("Message.ASegmentFileIsMissingFromTheHistory"));
                double start = double.Parse(values[1], CultureInfo.InvariantCulture);
                double end = double.Parse(values[2], CultureInfo.InvariantCulture);
                if (sequence == 0)
                {
                    double first = _native[Array.IndexOf(_tracks, track)].FirstFrameSeconds;
                    if (double.IsFinite(first)) start = Math.Max(start, first);
                }
                track.Buffer.RegisterClosedSegment(new MediaSegment(Path.Combine(track.Root, name), TimeSpan.FromSeconds(start), TimeSpan.FromSeconds(end)));
                track.LastSequence = sequence;
                lock (_gate) track.ClosedEnd = end;
            }
            track.LastManifestWriteUtc = writeUtc;
            track.LastManifestLength = length;
        }
    }

    public async Task StopAsync()
    {
        try { await _stopGate.WaitAsync(); }
        catch (ObjectDisposedException) { return; }
        try
        {
            lock (_gate) { if (_stopped) return; }
            _stopRequested = true;
            await Task.WhenAll(_native.Select(native => native.StopAsync()));
            if (!IsCaptureExited())
            {
                await TryWriteQuitAsync();
                using var deadline = new CancellationTokenSource(TimeSpan.FromSeconds(5));
                try { await _capture.WaitForExitAsync(deadline.Token); }
                catch (OperationCanceledException)
                {
                    CaptureProcesses.TryKill(_capture);
                    try { await _capture.WaitForExitAsync(); }
                    catch (Exception exitError) when (exitError is Win32Exception or InvalidOperationException or ObjectDisposedException) { }
                }
                catch (Exception exitError) when (exitError is Win32Exception or InvalidOperationException or ObjectDisposedException) { }
            }
            await _watcher;
            if (_audio is not null) await _audio.DisposeAsync();
            await RecordAudioMetricsAsync(force: true);
            Task[] saves;
            lock (_gate) saves = _saves.ToArray();
            try { await Task.WhenAll(saves); }
            catch (Exception error) { lock (_gate) _error ??= error.Message; }
            await Task.WhenAll(_outputReader, _errorReader);
            bool preserveBuffer;
            string[] captureLog;
            lock (_gate)
            {
                preserveBuffer = _error is not null;
                captureLog = _errors.ToArray();
            }
            try { await File.WriteAllLinesAsync(Path.Combine(_sessionRoot, "capture.log"), captureLog); }
            catch (Exception error) when (error is IOException or UnauthorizedAccessException) { lock (_gate) _error ??= error.Message; }
            // После обрыва закрытые сегменты остаются доступны для восстановления записи.
            if (!preserveBuffer)
            {
                foreach (Track track in _tracks)
                foreach (string file in Directory.EnumerateFiles(track.Root, "part*." + ReplayExport.Extension))
                {
                    string relative = Path.GetRelativePath(track.Root, Path.GetFullPath(file));
                    if (Path.GetFileName(relative) != relative) throw new IOException(Localization.Text("Message.ThePathIsOutsideTheSessionDirectory"));
                    try { File.Delete(file); }
                    catch (Exception error) when (error is IOException or UnauthorizedAccessException) { }
                }
            }
            long remainingBytes = preserveBuffer ? MeasureBufferBytes() : MeasureDiskBufferBytes();
            lock (_gate)
            {
                _bufferBytes = remainingBytes;
                _closedEnd = 0;
                _stopped = true;
            }
        }
        finally { try { _stopGate.Release(); } catch (ObjectDisposedException) { } }
    }

    public async ValueTask DisposeAsync()
    {
        if (Interlocked.Exchange(ref _disposed, 1) != 0) return;
        try { await StopAsync(); }
        finally
        {
            if (_audio is not null)
            {
                try { await _audio.DisposeAsync(); } catch (Exception) { }
            }
            foreach (NativeCaptureBridge native in _native)
            {
                try { await native.DisposeAsync(); } catch (Exception) { }
            }
            try { _capture.Dispose(); } catch (Exception) { }
            try { _stopGate.Dispose(); } catch (Exception) { }
        }
    }

    private long MeasureBufferBytes() => _tracks.Sum(track => track.Buffer.TotalBytes);

    private long MeasureDiskBufferBytes()
    {
        long bytes = 0;
        foreach (Track track in _tracks)
        foreach (string file in Directory.EnumerateFiles(track.Root, "part*." + ReplayExport.Extension))
        {
            try { bytes += new FileInfo(file).Length; }
            // Снятие reservation может удалить старый фрагмент между перечислением и чтением размера.
            catch (FileNotFoundException) { }
        }
        return bytes;
    }
}
