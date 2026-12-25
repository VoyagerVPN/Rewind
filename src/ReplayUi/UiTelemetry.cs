using System.Diagnostics;
using System.IO;
using System.Text.Json;
using System.Threading.Channels;
using System.Windows.Threading;

namespace Rewind.Preview;

public sealed class UiTelemetry : IDisposable
{
    private const int MaxSessionLogs = 10;
    private const int FlushBatchLines = 16;
    private static readonly TimeSpan FlushInterval = TimeSpan.FromMilliseconds(500);
    private static readonly JsonSerializerOptions IndentedJsonOptions = new() { WriteIndented = true };

    private readonly Dispatcher _dispatcher;
    private readonly Func<bool> _visible;
    private readonly string _directory;
    private readonly object _gate = new();
    private readonly object _timerGate = new();
    private readonly List<double> _openings = [];
    private sealed class ProbeLane(DispatcherPriority priority, string eventName)
    {
        public readonly DispatcherPriority Priority = priority;
        public readonly string EventName = eventName;
        public readonly Queue<(double Delay, bool Visible)> Samples = new();
        public int Pending;
    }
    private readonly ProbeLane _background = new(DispatcherPriority.Background, "ui-delay");
    private readonly ProbeLane _input = new(DispatcherPriority.Input, "ui-input-delay");
    private readonly Timer _timer;
    private readonly Channel<string> _events = Channel.CreateBounded<string>(new BoundedChannelOptions(512) { FullMode = BoundedChannelFullMode.DropOldest });
    private readonly Task _writer;
    private volatile bool _probesEnabled;
    private volatile bool _disposed;

    public UiTelemetry(Dispatcher dispatcher, string directory, Func<bool> visible)
    {
        _dispatcher = dispatcher;
        _directory = directory;
        _visible = visible;
        string events = Path.Combine(directory, $"session-{DateTime.UtcNow:yyyyMMdd-HHmmss-fff}-{Guid.NewGuid():N}.jsonl");
        _writer = Task.Run(() => WriteLoopAsync(directory, events));

        bool initialVisible = false;
        try { initialVisible = _dispatcher.CheckAccess() && _visible(); }
        catch (InvalidOperationException) { }
        _probesEnabled = initialVisible;
        _timer = new Timer(_ => Probe(), null, initialVisible ? 0 : Timeout.Infinite, initialVisible ? 100 : Timeout.Infinite);
        Event("session", new { processId = Environment.ProcessId, processorCount = Environment.ProcessorCount,
            build = AppVersion.RuntimeInfo(), arguments = Environment.GetCommandLineArgs() });
    }

    private async Task WriteLoopAsync(string directory, string eventsPath)
    {
        try
        {
            Directory.CreateDirectory(directory);
            PruneOldSessionLogs(directory, MaxSessionLogs - 1);
            await using var output = new StreamWriter(new FileStream(eventsPath, FileMode.CreateNew, FileAccess.Write, FileShare.Read, 16384, useAsync: true));
            int pendingLines = 0;
            long lastFlush = Stopwatch.GetTimestamp();
            while (await _events.Reader.WaitToReadAsync().ConfigureAwait(false))
            {
                while (_events.Reader.TryRead(out string? line))
                {
                    await output.WriteLineAsync(line).ConfigureAwait(false);
                    pendingLines++;
                    if (pendingLines >= FlushBatchLines || Stopwatch.GetElapsedTime(lastFlush) >= FlushInterval)
                    {
                        await output.FlushAsync().ConfigureAwait(false);
                        pendingLines = 0;
                        lastFlush = Stopwatch.GetTimestamp();
                    }
                }
                if (pendingLines > 0 && Stopwatch.GetElapsedTime(lastFlush) >= FlushInterval)
                {
                    await output.FlushAsync().ConfigureAwait(false);
                    pendingLines = 0;
                    lastFlush = Stopwatch.GetTimestamp();
                }
            }
            if (pendingLines > 0) await output.FlushAsync().ConfigureAwait(false);
        }
        catch (Exception error) when (error is IOException or UnauthorizedAccessException)
        {
            Trace.TraceWarning("UiTelemetry writer stopped: {0}", error.Message);
        }
    }

    private static void PruneOldSessionLogs(string directory, int keepExisting)
    {
        try
        {
            FileInfo[] files = new DirectoryInfo(directory).GetFiles("session-*.jsonl");
            if (files.Length <= keepExisting) return;
            foreach (FileInfo obsolete in files.OrderByDescending(file => file.LastWriteTimeUtc).Skip(keepExisting))
            {
                try { obsolete.Delete(); }
                catch (Exception error) when (error is IOException or UnauthorizedAccessException) { }
            }
        }
        catch (Exception error) when (error is IOException or UnauthorizedAccessException) { }
    }

    public void SetVisible(bool visible)
    {
        if (_disposed) return;
        bool previous = _probesEnabled;
        _probesEnabled = visible;
        if (visible == previous) return;
        lock (_timerGate)
        {
            if (_disposed) return;
            _timer.Change(visible ? 0 : Timeout.Infinite, visible ? 100 : Timeout.Infinite);
        }
    }

    private void Probe()
    {
        if (_disposed || !_probesEnabled) return;
        QueueProbe(_background);
        QueueProbe(_input);
    }

    private void QueueProbe(ProbeLane lane)
    {
        // Голодание фоновой очереди не должно подавлять независимую проверку ввода.
        if (Interlocked.Exchange(ref lane.Pending, 1) != 0) return;
        long start = Stopwatch.GetTimestamp();
        try
        {
            _dispatcher.BeginInvoke(lane.Priority, () =>
            {
                double delay = Stopwatch.GetElapsedTime(start).TotalMilliseconds;
                bool visible = _visible();
                lock (_gate)
                {
                    lane.Samples.Enqueue((delay, visible));
                    while (lane.Samples.Count > 2048) lane.Samples.Dequeue();
                }
                Interlocked.Exchange(ref lane.Pending, 0);
                if (delay > 30) Event(lane.EventName, new { milliseconds = delay, visible, priority = lane.Priority.ToString() });
            });
        }
        catch (Exception error) when (error is TaskCanceledException or InvalidOperationException)
        {
            Interlocked.Exchange(ref lane.Pending, 0);
        }
    }

    public void Opening(double milliseconds)
    {
        lock (_gate) { _openings.Add(milliseconds); if (_openings.Count > 256) _openings.RemoveAt(0); }
        Event("opening-frame-submitted", new { milliseconds });
    }
    public void Event(string name, object data) => _events.Writer.TryWrite(JsonSerializer.Serialize(new { utc = DateTime.UtcNow, name, data }));
    private sealed class OperationTiming(UiTelemetry owner, string stage) : IDisposable
    {
        private UiTelemetry? _owner = owner;
        private readonly long _started = Stopwatch.GetTimestamp();
        public void Dispose()
        {
            UiTelemetry? current = Interlocked.Exchange(ref _owner, null);
            if (current is null) return;
            double milliseconds = Stopwatch.GetElapsedTime(_started).TotalMilliseconds;
            if (milliseconds > 30)
                current.Event("ui-operation", new { stage, milliseconds, visible = current._visible() });
        }
    }
    // Область замера используется на UI-потоке и завершается также при исключении.
    public IDisposable Measure(string stage) => new OperationTiming(this, stage);
    public string Summary()
    {
        lock (_gate)
        {
            double[] visible = _background.Samples.Where(item => item.Visible).Select(item => item.Delay).ToArray();
            return Localization.Format("Telemetry.Summary",
                Percentile(_openings, 0.5),
                _openings.Count,
                Percentile(visible, 0.95),
                visible.DefaultIfEmpty().Max());
        }
    }
    public async Task<string> SnapshotAsync()
    {
        object snapshot;
        lock (_gate)
        {
            using Process process = Process.GetCurrentProcess();
            snapshot = new { utc = DateTime.UtcNow, processId = Environment.ProcessId, workingSetBytes = process.WorkingSet64, privateBytes = process.PrivateMemorySize64,
                openingsMilliseconds = _openings.ToArray(),
                delays = _background.Samples.Select(item => new { milliseconds = item.Delay, visible = item.Visible }).ToArray(),
                inputDelays = _input.Samples.Select(item => new { milliseconds = item.Delay, visible = item.Visible }).ToArray() };
        }
        Directory.CreateDirectory(_directory);
        string path = Path.Combine(_directory, $"metrics-{DateTime.UtcNow:yyyyMMdd-HHmmss-fff}.json");
        await File.WriteAllTextAsync(path, JsonSerializer.Serialize(snapshot, IndentedJsonOptions));
        Event("snapshot", new { file = Path.GetFileName(path) });
        return path;
    }
    private static double Percentile(IEnumerable<double> samples, double percentile)
    {
        double[] ordered = samples.Order().ToArray();
        return ordered.Length == 0 ? 0 : ordered[(int)Math.Ceiling((ordered.Length - 1) * percentile)];
    }
    public void Dispose()
    {
        lock (_timerGate)
        {
            if (_disposed) return;
            _disposed = true;
            _probesEnabled = false;
            _timer.Dispose();
        }
        _events.Writer.TryComplete();
        try { _writer.Wait(TimeSpan.FromSeconds(2)); }
        catch (AggregateException) { }
    }
}
