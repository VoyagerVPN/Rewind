using System.ComponentModel;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.IO.Pipes;
using System.Text.Json;

namespace Rewind.Preview;

// Управляет долгоживущим дочерним --media-worker процессом с автоматическим перезапуском при падении/таймауте.
internal sealed class MediaWorkerProcess : IAsyncDisposable
{
    private sealed class Session : IDisposable
    {
        public readonly Process Process;
        public readonly NamedPipeServerStream Pipe;
        public readonly StreamReader Reader;
        public readonly StreamWriter Writer;

        public Session(Process process, NamedPipeServerStream pipe)
        {
            Process = process;
            Pipe = pipe;
            Reader = new StreamReader(pipe, leaveOpen: true);
            Writer = new StreamWriter(pipe, leaveOpen: true) { AutoFlush = true };
        }

        public void Dispose()
        {
            try { Writer.Dispose(); } catch (IOException) { } catch (ObjectDisposedException) { }
            try { Reader.Dispose(); } catch (IOException) { } catch (ObjectDisposedException) { }
            try { Pipe.Dispose(); } catch (IOException) { } catch (ObjectDisposedException) { }
            TryKill(Process);
            Process.Dispose();
        }
    }

    private readonly SemaphoreSlim _gate = new(1, 1);
    private Session? _session;
    private long _nextId;
    private int _disposed;

    public static MediaWorkerProcess Shared { get; } = new();

    public async Task<MediaWorkerResponse> ExecuteAsync(
        Func<long, MediaWorkerCommand> buildCommand,
        TimeSpan timeout,
        CancellationToken cancellation)
    {
        ObjectDisposedException.ThrowIf(Volatile.Read(ref _disposed) != 0, this);
        await _gate.WaitAsync(cancellation).ConfigureAwait(false);
        try
        {
            ObjectDisposedException.ThrowIf(Volatile.Read(ref _disposed) != 0, this);
            Session session = await EnsureSessionAsync(cancellation).ConfigureAwait(false);
            long id = Interlocked.Increment(ref _nextId);
            MediaWorkerCommand command = buildCommand(id);

            using var deadline = CancellationTokenSource.CreateLinkedTokenSource(cancellation);
            deadline.CancelAfter(timeout);
            cancellation.ThrowIfCancellationRequested();
            bool commandSent = false;
            try
            {
                commandSent = true;
                await session.Writer.WriteLineAsync(JsonSerializer.Serialize(command).AsMemory(), deadline.Token).ConfigureAwait(false);
                string? line = await session.Reader.ReadLineAsync(deadline.Token).ConfigureAwait(false);
                if (line is null)
                    throw new IOException("Media worker closed the control pipe unexpectedly.");
                MediaWorkerResponse response = JsonSerializer.Deserialize<MediaWorkerResponse>(line)
                    ?? throw new InvalidDataException("Media worker returned an invalid response.");
                if (response.Id != id)
                    throw new InvalidDataException("Media worker response id mismatch.");
                return response;
            }
            catch (OperationCanceledException) when (cancellation.IsCancellationRequested)
            {
                if (commandSent)
                    ResetSessionLocked();
                throw;
            }
            catch (OperationCanceledException) when (!cancellation.IsCancellationRequested)
            {
                ResetSessionLocked();
                throw new TimeoutException($"Media worker command '{command.Kind}' timed out.");
            }
            catch (Exception error) when (error is IOException or InvalidDataException or JsonException or ObjectDisposedException)
            {
                ResetSessionLocked();
                throw;
            }
        }
        finally
        {
            _gate.Release();
        }
    }

    public static Exception ToException(MediaWorkerResponse response) => response.ErrorKind switch
    {
        "not-found" => new FileNotFoundException(response.Error ?? "File not found."),
        "invalid-data" => new InvalidDataException(response.Error ?? "Invalid media data."),
        "not-supported" => new NotSupportedException(response.Error ?? "Operation not supported."),
        "timeout" => new TimeoutException(response.Error ?? "Operation timed out."),
        "invalid-arg" => new ArgumentException(response.Error ?? "Invalid argument."),
        _ => new InvalidOperationException(response.Error ?? "Media worker command failed."),
    };

    private async Task<Session> EnsureSessionAsync(CancellationToken cancellation)
    {
        if (_session is { } existing && IsAlive(existing))
            return existing;

        ResetSessionLocked();
        string pipeName = "rewind-media-" + Guid.NewGuid().ToString("N");
        var pipe = new NamedPipeServerStream(pipeName, PipeDirection.InOut, 1, PipeTransmissionMode.Byte, PipeOptions.Asynchronous | PipeOptions.CurrentUserOnly);
        string executable = Environment.ProcessPath ?? Path.Combine(AppContext.BaseDirectory, "Rewind.exe");
        var info = new ProcessStartInfo(executable)
        {
            UseShellExecute = false,
            CreateNoWindow = true,
            RedirectStandardError = true,
            RedirectStandardOutput = true,
        };
        info.ArgumentList.Add("--media-worker");
        info.ArgumentList.Add(pipeName);
        info.ArgumentList.Add(Environment.ProcessId.ToString(CultureInfo.InvariantCulture));
        info.Environment["REWIND_UI_LANGUAGE"] = Localization.Language;

        Process? process = null;
        try
        {
            process = Process.Start(info) ?? throw new InvalidOperationException("Could not start media worker process.");
            ProcessJobObject.Attach(process);
            _ = DrainAsync(process.StandardOutput);
            _ = DrainAsync(process.StandardError);
            using var connectTimeout = CancellationTokenSource.CreateLinkedTokenSource(cancellation);
            connectTimeout.CancelAfter(TimeSpan.FromSeconds(10));
            await pipe.WaitForConnectionAsync(connectTimeout.Token).ConfigureAwait(false);
            var session = new Session(process, pipe);
            _session = session;
            return session;
        }
        catch
        {
            pipe.Dispose();
            if (process is not null)
            {
                TryKill(process);
                process.Dispose();
            }
            throw;
        }
    }

    private static bool IsAlive(Session session)
    {
        try { return !session.Process.HasExited && session.Pipe.IsConnected; }
        catch (Exception error) when (error is InvalidOperationException or Win32Exception or ObjectDisposedException) { return false; }
    }

    private void ResetSessionLocked()
    {
        Session? current = _session;
        _session = null;
        current?.Dispose();
    }

    public async ValueTask DisposeAsync()
    {
        if (Interlocked.Exchange(ref _disposed, 1) != 0) return;
        await _gate.WaitAsync().ConfigureAwait(false);
        try
        {
            if (_session is { } session && IsAlive(session))
            {
                try
                {
                    long id = Interlocked.Increment(ref _nextId);
                    using var closeTimeout = new CancellationTokenSource(TimeSpan.FromSeconds(1));
                    await session.Writer.WriteLineAsync(JsonSerializer.Serialize(new MediaWorkerCommand(id, "close")).AsMemory(), closeTimeout.Token).ConfigureAwait(false);
                    _ = await session.Reader.ReadLineAsync(closeTimeout.Token).ConfigureAwait(false);
                }
                catch (Exception error) when (error is IOException or OperationCanceledException or ObjectDisposedException) { }
            }
            ResetSessionLocked();
        }
        finally
        {
            _gate.Release();
            _gate.Dispose();
        }
    }

    private static void TryKill(Process process)
    {
        try { if (!process.HasExited) process.Kill(entireProcessTree: true); }
        catch (Exception error) when (error is Win32Exception or InvalidOperationException or ObjectDisposedException) { }
    }

    private static async Task DrainAsync(StreamReader reader)
    {
        try { while (await reader.ReadLineAsync().ConfigureAwait(false) is not null) { } }
        catch (Exception error) when (error is IOException or ObjectDisposedException or InvalidOperationException) { }
    }
}
