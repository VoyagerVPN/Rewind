using System.Collections.Concurrent;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.IO.Pipes;
using System.Text.Json;
using System.Text.Json.Serialization;
using System.Threading.Channels;

namespace Rewind.Preview;

internal sealed record VideoCommand(string Kind, string? File = null, long Handle = 0, long Time = 0, bool Headless = false, bool Paused = false, bool Software = false, bool AllowDamaged = false, long Id = 0, [property: JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] VideoProbeProof? Validation = null, [property: JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] string? Language = null);
public sealed record VideoPlaybackStatistics(int? DecodedFrames, int? DisplayedFrames, int? LostFrames, bool SoftwareForced);
internal sealed record VideoMessage(string Kind, long Time = 0, uint Vout = 0, string? Error = null, string? Details = null, VideoPlaybackStatistics? Statistics = null, long Id = 0, bool DamageConfirmed = false, VideoProbeProof? Validation = null);
internal sealed class VideoTimeEventArgs(long time) : EventArgs { public long Time { get; } = time; }

// Декодер изолирован в дочернем процессе; сбой нативного libmpv не обрушивает UI.
internal sealed class VideoProcess
{
    private sealed class Connection(Process process, NamedPipeServerStream pipe, string file, long time)
    {
        public Process Process { get; } = process;
        public int ProcessId { get; } = process.Id;
        public string File { get; } = file;
        public long RequestedTime { get; } = time;
        public NamedPipeServerStream Pipe { get; } = pipe;
        public CancellationTokenSource Cancellation { get; } = new();
        public Channel<VideoCommand> Commands { get; } = Channel.CreateUnbounded<VideoCommand>(new() { SingleReader = true });
        public TaskCompletionSource Opened { get; } = new(TaskCreationOptions.RunContinuationsAsynchronously);
        public TaskCompletionSource Started { get; } = new(TaskCreationOptions.RunContinuationsAsynchronously);
        public long LastMessage = Stopwatch.GetTimestamp();
        public int Connected;
        public int Failed;
        public ConcurrentDictionary<long, TaskCompletionSource<long>> Pending { get; } = new();
    }
    private Connection? _connection;
    private long _nextRequest;
    private long _time;
    private uint _vout;
    private VideoPlaybackStatistics? _statistics;
    public VideoPlaybackStatistics? Statistics => Volatile.Read(ref _statistics);
    public int? ProcessId => _connection?.ProcessId;
    public long Time { get => Interlocked.Read(ref _time); set => Send(new("seek", Time: value)); }
    public uint VoutCount => Volatile.Read(ref _vout);
    public event EventHandler<EventArgs>? Playing, EndReached, EncounteredError;
    public event EventHandler<VideoTimeEventArgs>? TimeChanged;
    public string? Error { get; private set; }
    public string? ErrorDetails { get; private set; }
    public string? OverlayCompatibility { get; private set; }
    public bool FailureMayIndicateDamage { get; private set; }

    public async Task OpenAsync(string file, nint handle, long time, bool headless, CancellationToken cancellation, bool software = false, bool allowDamaged = false, string? cacheDirectory = null)
    {
        if (_connection is not null) await StopAsync();
        string name = "rewind-video-" + Guid.NewGuid().ToString("N");
        var pipe = new NamedPipeServerStream(name, PipeDirection.InOut, 1, PipeTransmissionMode.Byte, PipeOptions.Asynchronous | PipeOptions.CurrentUserOnly);
        var start = new ProcessStartInfo(Environment.ProcessPath!) { UseShellExecute = false, CreateNoWindow = true, RedirectStandardOutput = true, RedirectStandardError = true };
        start.Environment["REWIND_UI_LANGUAGE"] = Localization.Language;
        if (!string.IsNullOrWhiteSpace(cacheDirectory)) start.Environment["REWIND_VIDEO_CACHE"] = cacheDirectory;
        if (string.Equals(Path.GetFileNameWithoutExtension(Environment.ProcessPath), "dotnet", StringComparison.OrdinalIgnoreCase))
            start.ArgumentList.Add(typeof(VideoProcess).Assembly.Location);
        start.ArgumentList.Add("--video-worker"); start.ArgumentList.Add(name); start.ArgumentList.Add(Environment.ProcessId.ToString(System.Globalization.CultureInfo.InvariantCulture));
        Process? process = null;
        try
        {
            process = Process.Start(start) ?? throw new InvalidOperationException(Localization.Text("Message.CouldNotStartTheVideoPlayer"));
            ProcessJobObject.Attach(process);
        }
        catch
        {
            if (process is not null)
            {
                TryKill(process);
                process.Dispose();
            }
            pipe.Dispose();
            throw;
        }
        var connection = new Connection(process, pipe, file, time); _connection = connection;
        Interlocked.Exchange(ref _time, time); Volatile.Write(ref _vout, 0); Volatile.Write(ref _statistics, null); Error = ErrorDetails = OverlayCompatibility = null; FailureMayIndicateDamage = false;
        _ = DrainAsync(process.StandardOutput); _ = DrainAsync(process.StandardError);
        using var deadline = CancellationTokenSource.CreateLinkedTokenSource(cancellation);
        deadline.CancelAfter(TimeSpan.FromSeconds(10));
        try
        {
            await pipe.WaitForConnectionAsync(deadline.Token);
            Interlocked.Exchange(ref connection.Connected, 1);
            _ = ReadAsync(connection); _ = WriteAsync(connection); _ = WatchAsync(connection);
            connection.Commands.Writer.TryWrite(new("language", Language: Localization.Language));
            connection.Commands.Writer.TryWrite(new("open", file, handle.ToInt64(), time, headless, Software: software, AllowDamaged: allowDamaged, Validation: allowDamaged ? null : VideoProbeCache.Candidate(file, time / 1000d)));
            await connection.Opened.Task.WaitAsync(deadline.Token);
        }
        catch (Exception error)
        {
            await StopAsync();
            cancellation.ThrowIfCancellationRequested();
            throw new InvalidOperationException(Error ?? Localization.Text("Message.TheVideoPlayerDidNotFinishOpeningTheReplayTryAgain"), error);
        }
    }

    public void SetPause(bool paused) => Send(new("pause", Paused: paused));
    public void SetLanguage(string language) => Send(new("language", Language: language));
    public async Task SeekAsync(long time, CancellationToken cancellation = default)
        => await RequestAsync(new("seek", Time: time), cancellation);
    public async Task SetPauseAsync(bool paused, CancellationToken cancellation = default)
        => await RequestAsync(new("pause", Paused: paused), cancellation);
    private async Task RequestAsync(VideoCommand command, CancellationToken cancellation)
    {
        Connection connection = _connection ?? throw new IOException(Localization.Text("Message.TheVideoPlayerExited"));
        long id = Interlocked.Increment(ref _nextRequest);
        var completion = new TaskCompletionSource<long>(TaskCreationOptions.RunContinuationsAsynchronously);
        connection.Pending[id] = completion;
        try
        {
            if (connection.Failed != 0 || !connection.Commands.Writer.TryWrite(command with { Id = id })) throw new IOException(Error ?? Localization.Text("Message.TheVideoPlayerIsNotResponding"));
            await completion.Task.WaitAsync(TimeSpan.FromSeconds(8), cancellation);
        }
        finally { connection.Pending.TryRemove(id, out _); }
    }
    public async Task WaitUntilReadyAsync(CancellationToken cancellation)
    {
        Connection connection = _connection ?? throw new IOException(Localization.Text("Message.TheVideoPlayerExited"));
        await connection.Started.Task.WaitAsync(cancellation);
        if (connection.Failed != 0) throw new InvalidOperationException(Error ?? Localization.Text("Message.TheVideoPlayerStoppedWithAnError"));
    }
    private void Send(VideoCommand command) => _connection?.Commands.Writer.TryWrite(command);
    private async Task ReadAsync(Connection connection)
    {
        CancellationToken token = connection.Cancellation.Token;
        try
        {
            using var reader = new StreamReader(connection.Pipe, leaveOpen: true);
            while (await reader.ReadLineAsync(token) is string line)
            {
                VideoMessage message = JsonSerializer.Deserialize<VideoMessage>(line) ?? throw new IOException(Localization.Text("Message.EmptyResponseFromTheVideoPlayer"));
                Interlocked.Exchange(ref connection.LastMessage, Stopwatch.GetTimestamp());
                // Закрываемый процесс ещё может дописывать ответы: читаем их без публикации в UI.
                if (!ReferenceEquals(_connection, connection)) continue;
                long previousTime = Interlocked.Read(ref _time);
                if (message.Statistics is not null) Volatile.Write(ref _statistics, message.Statistics);
                if (message.Kind is "state" or "playing") { Interlocked.Exchange(ref _time, message.Time); Volatile.Write(ref _vout, message.Vout); }
                switch (message.Kind)
                {
                    case "opening": break;
                    case "overlay-compatibility": OverlayCompatibility = message.Details; break;
                    case "ready":
                        Interlocked.Exchange(ref _time, message.Time);
                        if (connection.Pending.TryGetValue(message.Id, out TaskCompletionSource<long>? request)) request.TrySetResult(message.Time);
                        break;
                    case "opened":
                        VideoProbeCache.Remember(connection.File, connection.RequestedTime / 1000d, message.Validation);
                        connection.Opened.TrySetResult(); break;
                    case "playing": Playing?.Invoke(this, EventArgs.Empty); connection.Started.TrySetResult(); break;
                    case "state": if (message.Time != previousTime) TimeChanged?.Invoke(this, new(message.Time)); break;
                    case "ended": EndReached?.Invoke(this, EventArgs.Empty); break;
                    case "error": ErrorDetails = message.Details; Fail(connection, message.Error ?? Localization.Text("Message.CouldNotPlayTheVideo"), rememberPosition: message.DamageConfirmed); return;
                }
            }
            Fail(connection, Localization.Text("Message.TheVideoPlayerStoppedWithAnErrorTheFileMayBeDamagedYouCanOpenAnot"));
        }
        catch (Exception error) when (error is IOException or OperationCanceledException or ObjectDisposedException or JsonException)
        { Fail(connection, Localization.Text("Message.TheConnectionToTheVideoPlayerWasLostYouCanOpenAnotherReplay")); }
    }
    private async Task WriteAsync(Connection connection)
    {
        CancellationToken token = connection.Cancellation.Token;
        try
        {
            using var writer = new StreamWriter(connection.Pipe, leaveOpen: true) { AutoFlush = true };
            await foreach (VideoCommand command in connection.Commands.Reader.ReadAllAsync(token))
                await writer.WriteLineAsync(JsonSerializer.Serialize(command).AsMemory(), token);
        }
        catch (Exception error) when (error is IOException or OperationCanceledException or ObjectDisposedException)
        { Fail(connection, Localization.Text("Message.TheVideoPlayerIsNotRespondingYouCanOpenAnotherReplay")); }
    }
    private async Task WatchAsync(Connection connection)
    {
        CancellationToken token = connection.Cancellation.Token;
        try
        {
            while (!token.IsCancellationRequested)
            {
                await Task.Delay(250, token);
                if (!ReferenceEquals(_connection, connection)) return;
                bool exited;
                try { exited = connection.Process.HasExited; }
                catch (Exception error) when (error is InvalidOperationException or Win32Exception) { exited = true; }
                // До получения "opened" время открытия ограничено 10-секундным дедлайном OpenAsync.
                bool opened = connection.Opened.Task.IsCompleted;
                if (exited || (opened && Stopwatch.GetElapsedTime(Interlocked.Read(ref connection.LastMessage)).TotalSeconds > 5))
                { Fail(connection, Localization.Text("Message.TheVideoPlayerIsNotRespondingYouCanOpenAnotherReplay"), rememberPosition: exited); return; }
            }
        }
        catch (OperationCanceledException) { }
    }
    private void Fail(Connection connection, string message, bool rememberPosition = true)
    {
        if (!ReferenceEquals(_connection, connection) || Interlocked.Exchange(ref connection.Failed, 1) != 0) return;
        Error = message;
        FailureMayIndicateDamage = rememberPosition;
        foreach (TaskCompletionSource<long> request in connection.Pending.Values) request.TrySetException(new IOException(message));
        connection.Started.TrySetResult();
        if (!connection.Opened.Task.IsCompletedSuccessfully) connection.Opened.TrySetException(new InvalidOperationException(message));
        else EncounteredError?.Invoke(this, EventArgs.Empty);
    }
    public async Task StopAsync()
    {
        Connection? connection = Interlocked.Exchange(ref _connection, null);
        if (connection is null) return;
        var closeTimer = Stopwatch.StartNew();
        void Trace(string stage)
        {
            string? folder = Environment.GetEnvironmentVariable("REWIND_VIDEO_TRACE_FOLDER");
            if (folder is null) return;
            try { File.AppendAllText(Path.Combine(folder, $"video-close-{connection.ProcessId}.jsonl"), JsonSerializer.Serialize(new { stage, milliseconds = closeTimer.Elapsed.TotalMilliseconds }) + "\n"); }
            catch (Exception error) when (error is IOException or UnauthorizedAccessException) { }
        }
        Trace("start");
        try
        {
            bool connected = Volatile.Read(ref connection.Connected) != 0 && connection.Pipe.IsConnected;
            if (connected)
            {
                connection.Commands.Writer.TryWrite(new("close")); connection.Commands.Writer.TryComplete();
                Trace("close-queued");
                using var deadline = new CancellationTokenSource(TimeSpan.FromSeconds(2));
                // Дочерний HWND связывает очереди ввода: зависший worker может задержать dispatcher.
                // Watchdog должен завершать процесс независимо от доступности UI-потока.
                try { await connection.Process.WaitForExitAsync(deadline.Token).ConfigureAwait(false); }
                catch (OperationCanceledException)
                {
                    Trace("watchdog");
                    TryKill(connection.Process);
                    Trace("killed");
                    await WaitAfterKillAsync(connection.Process).ConfigureAwait(false);
                }
                catch (Exception error) when (error is InvalidOperationException or Win32Exception) { }
            }
            else
            {
                connection.Commands.Writer.TryComplete();
                connection.Cancellation.Cancel();
                connection.Pipe.Dispose();
                Trace("watchdog");
                TryKill(connection.Process);
                Trace("killed");
                await WaitAfterKillAsync(connection.Process).ConfigureAwait(false);
            }
            Trace("exited");
        }
        finally
        {
            foreach (TaskCompletionSource<long> request in connection.Pending.Values) request.TrySetCanceled();
            connection.Cancellation.Cancel(); Trace("cancelled");
            connection.Pipe.Dispose(); Trace("pipe-disposed");
            connection.Process.Dispose();
            Volatile.Write(ref _vout, 0);
        }
    }
    private static void TryKill(Process process)
    {
        try { if (!process.HasExited) process.Kill(entireProcessTree: true); }
        catch (Exception error) when (error is InvalidOperationException or Win32Exception) { }
    }
    private static async Task WaitAfterKillAsync(Process process)
    {
        using var deadline = new CancellationTokenSource(TimeSpan.FromSeconds(2));
        try { await process.WaitForExitAsync(deadline.Token).ConfigureAwait(false); }
        catch (Exception error) when (error is OperationCanceledException or InvalidOperationException or Win32Exception) { }
    }
    private static async Task DrainAsync(StreamReader reader)
    {
        try { char[] buffer = new char[2048]; while (await reader.ReadAsync(buffer) > 0) { } }
        catch (Exception error) when (error is IOException or ObjectDisposedException) { }
    }
}
