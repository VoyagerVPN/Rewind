using System.Buffers.Binary;
using System.Diagnostics;
using System.IO;
using System.IO.Pipes;
using System.Text;
using NAudio.Wave;

namespace Rewind.Preview;

// Изолированный долгоживущий MediaWorker декодирует до 3 дорожек через MediaCore (LGPL libav*) и стримит 6ch f32le PCM;
// видео обрабатывает отдельный mpv-процесс, а WASAPI IAudioClient в ReplayAudioOutput остаётся неизменным.
internal sealed class ReplayAudioStreams : IDisposable, IAsyncDisposable
{
    private const int ChannelCount = MediaWorkerAudioState.ChannelCount;
    private const int FrameBytes = MediaWorkerAudioState.FrameBytes;
    private const int HeaderBytes = MediaWorkerAudioState.HeaderBytes;
    private const int PipeBufferBytes = 65536;
    private const int MaxPacketPayloadBytes = 256 * 1024;
    private static readonly string[] AudioSourceNames = ["system", "discord", "microphone"];

    private readonly BufferedWaveProvider _buffer = new(WaveFormat.CreateIeeeFloatWaveFormat(MediaWorkerAudioState.SampleRate, ChannelCount), TimeSpan.FromSeconds(.3));
    private readonly double[] _gains = new double[3];
    private readonly bool[] _active = new bool[3];
    private readonly SemaphoreSlim _gate = new(1, 1);
    private readonly SemaphoreSlim _pumpWake = new(0, 1);
    private readonly SemaphoreSlim _dataArrived = new(0, 1);
    private readonly object _requestGate = new();
    private readonly object _bufferSync = new();
    private readonly object _pipeStateLock = new();
    private readonly ReplayAudioOutput _audioOutput;
    private readonly bool _ownsOutput;
    private readonly MediaWorkerProcess _worker = new();
    private ReplayAudioOutput.Lease? _output;

    private NamedPipeServerStream? _pcmPipe;
    private string? _pcmPipeName;
    private Task? _pipePump;
    private CancellationTokenSource? _pipeCancellation;
    private CancellationTokenSource? _requestCancellation;

    private Clip? _clip;
    private bool _decoderOpen;
    private volatile bool _playing;
    private double _target, _pausedPosition;
    private long _playStamp;
    private long _activeStreamId = -1;
    private long _eofStreamId = -1;
    private long _errorStreamId = -1;
    private string? _streamError;
    private int _generation;
    private int _disposed;

    public ReplayAudioStreams(ReplayAudioOutput? output = null)
    { _audioOutput = output ?? new ReplayAudioOutput(); _ownsOutput = output is null; }

    public int Count => _active.Count(active => active);
    public bool HasSource(int source) => _active[source];
    public double Position => _playing ? _target + Stopwatch.GetElapsedTime(_playStamp).TotalSeconds : _pausedPosition;

    private sealed class Mixer(BufferedWaveProvider buffer, double[] gains) : ISampleProvider
    {
        private readonly ISampleProvider _source = buffer.ToSampleProvider();
        private float[] _scratch = [];
        public WaveFormat WaveFormat { get; } = WaveFormat.CreateIeeeFloatWaveFormat(MediaWorkerAudioState.SampleRate, 2);
        public int Read(Span<float> output)
        {
            int count = output.Length;
            int frames = count / 2, required = frames * ChannelCount;
            if (_scratch.Length < required) _scratch = new float[required];
            int read = _source.Read(_scratch.AsSpan(0, required));
            if (read < required) _scratch.AsSpan(read, required - read).Clear();
            double gain0 = Volatile.Read(ref gains[0]);
            double gain1 = Volatile.Read(ref gains[1]);
            double gain2 = Volatile.Read(ref gains[2]);
            for (int frame = 0; frame < frames; frame++)
            {
                int input = frame * ChannelCount, target = frame * 2;
                output[target] = (float)Math.Clamp(_scratch[input] * gain0 + _scratch[input + 2] * gain1 + _scratch[input + 4] * gain2, -1, 1);
                output[target + 1] = (float)Math.Clamp(_scratch[input + 1] * gain0 + _scratch[input + 3] * gain1 + _scratch[input + 5] * gain2, -1, 1);
            }
            if (frames * 2 < count) output[(frames * 2)..].Clear();
            return count;
        }
    }

    public async Task StartAsync(Clip clip, double position, bool playing, CancellationToken cancellation)
    {
        ObjectDisposedException.ThrowIf(Volatile.Read(ref _disposed) != 0, this);
        _clip = clip;
        MediaAudioSlotDto[] slots = BuildSlots(clip);
        for (int source = 0; source < 3; source++)
            _active[source] = slots[source].File is not null;
        ReplayAudioOutput.Lease? previous = _output;
        _output = Count > 0 ? await _audioOutput.AcquireAsync(new Mixer(_buffer, _gains), cancellation).ConfigureAwait(false) : null;
        previous?.Dispose();
        await SeekCoreAsync(position, playing, forceOpen: true, cancellation).ConfigureAwait(false);
    }

    public void SetVolume(int source, double gain) => Volatile.Write(ref _gains[source], gain);

    public void Pause()
    { if (!_playing) return; _pausedPosition = Position; _playing = false; _output?.Pause(); }

    public void Resume()
    { if (_playing) return; _target = _pausedPosition; _playStamp = Stopwatch.GetTimestamp(); _playing = true; if (Count > 0) _output?.Play(); }

    public Task SeekAsync(double position, bool resume, CancellationToken cancellation = default) =>
        SeekCoreAsync(position, resume, forceOpen: false, cancellation);

    private static MediaAudioSlotDto[] BuildSlots(Clip clip)
    {
        var slots = new MediaAudioSlotDto[3];
        for (int source = 0; source < 3; source++)
        {
            int ordinal = clip.EmbeddedAudioSources is string[] sources
                ? Array.IndexOf(sources, AudioSourceNames[source])
                : source == 0 && clip.EmbeddedSystemAudio ? 0 : -1;
            string? external = clip.Audio.ElementAtOrDefault(source);
            if (ordinal >= 0)
                slots[source] = new MediaAudioSlotDto(clip.Video, ordinal);
            else if (!string.IsNullOrEmpty(external))
                slots[source] = new MediaAudioSlotDto(external, 0);
            else
                slots[source] = new MediaAudioSlotDto(null, 0);
        }
        return slots;
    }

    private CancellationTokenSource? ReplaceRequestCancellation(CancellationToken cancellation)
    {
        var next = CancellationTokenSource.CreateLinkedTokenSource(cancellation);
        lock (_requestGate)
        {
            if (Volatile.Read(ref _disposed) != 0)
            {
                next.Dispose();
                return null;
            }
            _requestCancellation?.Cancel();
            _requestCancellation = next;
            return next;
        }
    }

    private void CompleteRequestCancellation(CancellationTokenSource request)
    {
        lock (_requestGate)
        {
            if (ReferenceEquals(_requestCancellation, request)) _requestCancellation = null;
            request.Dispose();
        }
    }

    private void CancelActiveRequest()
    {
        lock (_requestGate)
        {
            _requestCancellation?.Cancel();
        }
    }

    private static void TrySignal(SemaphoreSlim signal)
    {
        try
        {
            if (signal.CurrentCount == 0)
                signal.Release();
        }
        catch (SemaphoreFullException) { }
        catch (ObjectDisposedException) { }
    }

    private void ResetActiveStreamAndBuffer()
    {
        lock (_bufferSync)
        {
            Volatile.Write(ref _activeStreamId, -1);
            Volatile.Write(ref _eofStreamId, -1);
            Volatile.Write(ref _errorStreamId, -1);
            Volatile.Write(ref _streamError, null);
            _buffer.ClearBuffer();
        }
        TrySignal(_pumpWake);
    }

    private async Task SeekCoreAsync(double position, bool resume, bool forceOpen, CancellationToken cancellation)
    {
        int generation = Interlocked.Increment(ref _generation);
        CancellationTokenSource? request = ReplaceRequestCancellation(cancellation);
        if (request is null) return;
        bool entered = false;
        try
        {
            // Drop stale buffered chunks immediately so a blocked pump drains the pipe instead of stalling seek.
            ResetActiveStreamAndBuffer();
            await _gate.WaitAsync(request.Token).ConfigureAwait(false);
            entered = true;
            request.Token.ThrowIfCancellationRequested();

            double clampedPosition = Math.Max(0, position);
            _target = _pausedPosition = clampedPosition;
            _playing = false;
            _output?.Stop();
            ResetActiveStreamAndBuffer();

            Clip? clip = _clip;
            if (clip is null || Count == 0)
            {
                await StopDecoderAsync().ConfigureAwait(false);
                if (resume && generation == Volatile.Read(ref _generation)) Resume();
                return;
            }

            long streamId = await StartWorkerStreamAsync(clip, clampedPosition, forceOpen, request.Token).ConfigureAwait(false);
            if (streamId < 0) return;
            request.Token.ThrowIfCancellationRequested();

            var timer = Stopwatch.StartNew();
            while (_buffer.BufferedDuration.TotalMilliseconds < 60)
            {
                request.Token.ThrowIfCancellationRequested();
                if (Volatile.Read(ref _errorStreamId) == streamId)
                {
                    string message = Volatile.Read(ref _streamError) ?? string.Empty;
                    throw new InvalidOperationException(Localization.Text("Message.CouldNotReadClipAudio") + message);
                }
                if (Volatile.Read(ref _eofStreamId) == streamId)
                    break;
                if (_pipePump is null || _pipePump.IsCompleted)
                {
                    if (Volatile.Read(ref _errorStreamId) == streamId)
                    {
                        string message = Volatile.Read(ref _streamError) ?? string.Empty;
                        throw new InvalidOperationException(Localization.Text("Message.CouldNotReadClipAudio") + message);
                    }
                    if (Volatile.Read(ref _eofStreamId) == streamId)
                        break;
                    if (_pipePump is { IsFaulted: true } faultedPump)
                    {
                        _decoderOpen = false;
                        await ResetPcmPipeAsync().ConfigureAwait(false);
                        await faultedPump.ConfigureAwait(false);
                    }
                    _decoderOpen = false;
                    await ResetPcmPipeAsync().ConfigureAwait(false);
                    throw new InvalidOperationException(Localization.Text("Message.CouldNotReadClipAudio"));
                }
                if (timer.Elapsed > TimeSpan.FromSeconds(10))
                    throw new TimeoutException(Localization.Text("Message.ClipAudioDidNotRespond"));

                try { await _dataArrived.WaitAsync(5, request.Token).ConfigureAwait(false); }
                catch (ObjectDisposedException) when (Volatile.Read(ref _disposed) != 0) { return; }
            }

            if (generation == Volatile.Read(ref _generation) && resume) Resume();
        }
        catch (OperationCanceledException) when (request.IsCancellationRequested) { }
        catch (ObjectDisposedException) when (Volatile.Read(ref _disposed) != 0) { }
        finally
        {
            if (entered)
            {
                try { _gate.Release(); } catch (ObjectDisposedException) { }
            }
            CompleteRequestCancellation(request);
        }
    }

    private async Task<long> StartWorkerStreamAsync(Clip clip, double position, bool forceOpen, CancellationToken token)
    {
        bool needOpen = forceOpen || !_decoderOpen || !IsPipePumpAlive();
        for (int attempt = 0; attempt < 2; attempt++)
        {
            if (needOpen && !IsPipePumpAlive())
                await ResetPcmPipeAsync().ConfigureAwait(false);

            string pipeName;
            NamedPipeServerStream pipe;
            Task? connectTask = null;
            lock (_pipeStateLock)
            {
                ObjectDisposedException.ThrowIf(Volatile.Read(ref _disposed) != 0, this);
                if (_pcmPipe is null)
                {
                    pipeName = "rewind-media-pcm-" + Guid.NewGuid().ToString("N");
                    pipe = new NamedPipeServerStream(
                        pipeName,
                        PipeDirection.In,
                        1,
                        PipeTransmissionMode.Byte,
                        PipeOptions.Asynchronous | PipeOptions.CurrentUserOnly,
                        PipeBufferBytes,
                        0);
                    _pcmPipe = pipe;
                    _pcmPipeName = pipeName;
                    // Keep pipe connect tied to its command timeout rather than rapid-seek cancellation.
                    connectTask = pipe.WaitForConnectionAsync(CancellationToken.None);
                    _ = connectTask.ContinueWith(
                        static t => { _ = t.Exception; },
                        CancellationToken.None,
                        TaskContinuationOptions.OnlyOnFaulted | TaskContinuationOptions.ExecuteSynchronously,
                        TaskScheduler.Default);
                }
                else
                {
                    pipe = _pcmPipe;
                    pipeName = _pcmPipeName!;
                }
            }

            long assignedId = -1;
            MediaWorkerResponse response;
            try
            {
                if (needOpen)
                {
                    MediaAudioSlotDto[] slots = BuildSlots(clip);
                    // Avoid cancelling ExecuteAsync mid-IPC: MediaWorkerProcess leaves an unread reply if cancelled by caller token.
                    response = await _worker.ExecuteAsync(id =>
                    {
                        assignedId = id;
                        Volatile.Write(ref _activeStreamId, id);
                        return new MediaWorkerCommand(
                            id,
                            "audio-open",
                            PositionSeconds: position,
                            PcmPipeName: pipeName,
                            AudioSlots: slots);
                    }, TimeSpan.FromSeconds(10), CancellationToken.None).ConfigureAwait(false);
                }
                else
                {
                    response = await _worker.ExecuteAsync(id =>
                    {
                        assignedId = id;
                        Volatile.Write(ref _activeStreamId, id);
                        return new MediaWorkerCommand(
                            id,
                            "audio-seek",
                            PositionSeconds: position);
                    }, TimeSpan.FromSeconds(5), CancellationToken.None).ConfigureAwait(false);
                }
            }
            catch (TimeoutException error)
            {
                ResetActiveStreamAndBuffer();
                await ResetPcmPipeAsync().ConfigureAwait(false);
                _decoderOpen = false;
                throw new TimeoutException(Localization.Text("Message.ClipAudioDidNotRespond"), error);
            }
            catch (IOException)
            {
                ResetActiveStreamAndBuffer();
                await ResetPcmPipeAsync().ConfigureAwait(false);
                _decoderOpen = false;
                token.ThrowIfCancellationRequested();
                if (attempt == 0)
                {
                    needOpen = true;
                    continue;
                }
                throw;
            }

            if (!response.Ok)
            {
                ResetActiveStreamAndBuffer();
                if (response.ErrorKind == "decoder-not-open" && attempt == 0)
                {
                    await ResetPcmPipeAsync().ConfigureAwait(false);
                    _decoderOpen = false;
                    needOpen = true;
                    continue;
                }
                if (connectTask is not null)
                    await ResetPcmPipeAsync().ConfigureAwait(false);
                _decoderOpen = false;
                throw new InvalidOperationException(Localization.Text("Message.CouldNotReadClipAudio") + (response.Error ?? string.Empty));
            }

            if (connectTask is not null)
            {
                using var connectDeadline = new CancellationTokenSource(TimeSpan.FromSeconds(5));
                try
                {
                    await connectTask.WaitAsync(connectDeadline.Token).ConfigureAwait(false);
                }
                catch
                {
                    ResetActiveStreamAndBuffer();
                    await ResetPcmPipeAsync().ConfigureAwait(false);
                    _decoderOpen = false;
                    throw;
                }

                CancellationTokenSource? pipeCts = null;
                lock (_pipeStateLock)
                {
                    if (Volatile.Read(ref _disposed) == 0 && ReferenceEquals(_pcmPipe, pipe))
                    {
                        pipeCts = new CancellationTokenSource();
                        _pipeCancellation = pipeCts;
                        CancellationToken pipeToken = pipeCts.Token;
                        _pipePump = Task.Run(() => RunPipePumpAsync(pipe, pipeToken), CancellationToken.None);
                    }
                }
                if (pipeCts is null)
                {
                    try { pipe.Dispose(); } catch (IOException) { } catch (ObjectDisposedException) { }
                    throw new ObjectDisposedException(nameof(ReplayAudioStreams));
                }
            }

            _decoderOpen = true;
            return assignedId;
        }

        return -1;
    }

    private bool IsPipePumpAlive() =>
        _pcmPipe is { IsConnected: true } && _pipePump is { IsCompleted: false };

    private async Task RunPipePumpAsync(NamedPipeServerStream pipe, CancellationToken token)
    {
        byte[] header = new byte[HeaderBytes];
        byte[] payload = new byte[12288];
        try
        {
            while (!token.IsCancellationRequested)
            {
                if (!await ReadExactAsync(pipe, header.AsMemory(0, HeaderBytes), token).ConfigureAwait(false))
                    break;

                long streamId = BinaryPrimitives.ReadInt64LittleEndian(header.AsSpan(0, 8));
                int payloadBytes = BinaryPrimitives.ReadInt32LittleEndian(header.AsSpan(8, 4));
                int flags = BinaryPrimitives.ReadInt32LittleEndian(header.AsSpan(12, 4));
                if (payloadBytes < 0 || payloadBytes > MaxPacketPayloadBytes)
                    break;

                if (payloadBytes > payload.Length)
                    payload = new byte[payloadBytes];

                if (payloadBytes > 0 && !await ReadExactAsync(pipe, payload.AsMemory(0, payloadBytes), token).ConfigureAwait(false))
                    break;

                if (streamId != Volatile.Read(ref _activeStreamId))
                    continue;

                if (flags == MediaWorkerAudioState.FlagEof)
                {
                    lock (_bufferSync)
                    {
                        if (Volatile.Read(ref _activeStreamId) == streamId)
                            Volatile.Write(ref _eofStreamId, streamId);
                    }
                    TrySignal(_dataArrived);
                    continue;
                }

                if (flags == MediaWorkerAudioState.FlagError)
                {
                    string message = payloadBytes > 0 ? Encoding.UTF8.GetString(payload, 0, payloadBytes) : string.Empty;
                    lock (_bufferSync)
                    {
                        if (Volatile.Read(ref _activeStreamId) == streamId)
                        {
                            Volatile.Write(ref _streamError, message);
                            Volatile.Write(ref _errorStreamId, streamId);
                        }
                    }
                    TrySignal(_dataArrived);
                    continue;
                }

                int aligned = payloadBytes / FrameBytes * FrameBytes;
                if (aligned <= 0) continue;

                while (!token.IsCancellationRequested && Volatile.Read(ref _activeStreamId) == streamId)
                {
                    bool added = false;
                    lock (_bufferSync)
                    {
                        if (Volatile.Read(ref _activeStreamId) != streamId)
                            break;
                        if (_buffer.BufferLength - _buffer.BufferedBytes >= aligned)
                        {
                            _buffer.AddSamples(payload, 0, aligned);
                            added = true;
                        }
                    }
                    if (added)
                    {
                        TrySignal(_dataArrived);
                        break;
                    }
                    try { await _pumpWake.WaitAsync(15, token).ConfigureAwait(false); }
                    catch (ObjectDisposedException) { return; }
                }
            }
        }
        catch (OperationCanceledException) when (token.IsCancellationRequested) { }
        catch (Exception error) when (error is IOException or ObjectDisposedException) { }
        finally
        {
            TrySignal(_dataArrived);
        }
    }

    private static async Task<bool> ReadExactAsync(Stream stream, Memory<byte> destination, CancellationToken token)
    {
        int offset = 0;
        while (offset < destination.Length)
        {
            int read = await stream.ReadAsync(destination[offset..], token).ConfigureAwait(false);
            if (read == 0) return false;
            offset += read;
        }
        return true;
    }

    private async Task ResetPcmPipeAsync()
    {
        CancellationTokenSource? pipeCancellation;
        NamedPipeServerStream? pipe;
        Task? pump;
        lock (_pipeStateLock)
        {
            pipeCancellation = _pipeCancellation;
            pipe = _pcmPipe;
            pump = _pipePump;
            _pipeCancellation = null;
            _pcmPipe = null;
            _pcmPipeName = null;
            _pipePump = null;
        }

        if (pipeCancellation is not null)
        {
            try { pipeCancellation.Cancel(); } catch (ObjectDisposedException) { }
        }
        TrySignal(_pumpWake);
        try { pipe?.Dispose(); } catch (IOException) { } catch (ObjectDisposedException) { }
        if (pump is not null)
        {
            try { await pump.ConfigureAwait(false); }
            catch (Exception error) when (error is OperationCanceledException or IOException or ObjectDisposedException) { }
        }
        pipeCancellation?.Dispose();
    }

    private async Task CleanupPipeAndWorkerAsync()
    {
        try
        {
            await ResetPcmPipeAsync().ConfigureAwait(false);
            await _worker.DisposeAsync().ConfigureAwait(false);
        }
        catch (Exception error) when (error is IOException or TimeoutException or OperationCanceledException or ObjectDisposedException or InvalidDataException)
        {
        }
    }

    private async Task StopDecoderAsync()
    {
        ResetActiveStreamAndBuffer();
        if (!_decoderOpen) return;
        _decoderOpen = false;
        try
        {
            // Rely on ExecuteAsync's internal deadline so timeout resets the control pipe instead of desyncing it.
            _ = await _worker.ExecuteAsync(
                id => new MediaWorkerCommand(id, "audio-stop"),
                TimeSpan.FromSeconds(2),
                CancellationToken.None).ConfigureAwait(false);
        }
        catch (Exception error) when (error is IOException or TimeoutException or OperationCanceledException or ObjectDisposedException or InvalidDataException)
        {
            await ResetPcmPipeAsync().ConfigureAwait(false);
        }
    }

    public async Task StopAsync()
    {
        if (Volatile.Read(ref _disposed) != 0) return;
        Interlocked.Increment(ref _generation);
        CancelActiveRequest();
        ResetActiveStreamAndBuffer();
        try { await _gate.WaitAsync().ConfigureAwait(false); }
        catch (ObjectDisposedException) { return; }
        try
        {
            _playing = false;
            _output?.Stop();
            await StopDecoderAsync().ConfigureAwait(false);
            ResetActiveStreamAndBuffer();
        }
        finally
        {
            try { _gate.Release(); } catch (ObjectDisposedException) { }
        }
    }

    public async ValueTask DisposeAsync()
    {
        if (Interlocked.Exchange(ref _disposed, 1) != 0) return;
        Interlocked.Increment(ref _generation);
        CancelActiveRequest();
        ResetActiveStreamAndBuffer();
        bool acquired = false;
        try
        {
            await _gate.WaitAsync().ConfigureAwait(false);
            acquired = true;
            _playing = false;
            _output?.Stop();
            await StopDecoderAsync().ConfigureAwait(false);
            await ResetPcmPipeAsync().ConfigureAwait(false);
            await _worker.DisposeAsync().ConfigureAwait(false);
            ResetActiveStreamAndBuffer();
        }
        catch (ObjectDisposedException) { }
        finally
        {
            if (acquired) _gate.Release();
            try { _output?.Dispose(); _output = null; }
            finally
            {
                if (_ownsOutput) _audioOutput.Dispose();
                if (acquired)
                {
                    _gate.Dispose();
                    _pumpWake.Dispose();
                    _dataArrived.Dispose();
                }
            }
        }
    }

    public void Dispose()
    {
        if (Interlocked.Exchange(ref _disposed, 1) != 0) return;
        Interlocked.Increment(ref _generation);
        CancelActiveRequest();
        ResetActiveStreamAndBuffer();
        bool acquired = false;
        try
        {
            acquired = _gate.Wait(TimeSpan.FromSeconds(2));
            if (acquired)
            {
                _playing = false;
                _output?.Stop();
                _decoderOpen = false;
                Task.Run(CleanupPipeAndWorkerAsync).Wait(TimeSpan.FromSeconds(2));
                ResetActiveStreamAndBuffer();
            }
            else
            {
                // Always tear down the pipe and dispose the worker even if an uncancellable audio-open still holds _gate.
                _playing = false;
                _output?.Stop();
                _decoderOpen = false;
                _ = Task.Run(CleanupPipeAndWorkerAsync);
            }
        }
        catch (ObjectDisposedException) { }
        catch (AggregateException) { }
        finally
        {
            if (acquired) _gate.Release();
            try { _output?.Dispose(); _output = null; }
            finally
            {
                if (_ownsOutput) _audioOutput.Dispose();
                if (acquired)
                {
                    _gate.Dispose();
                    _pumpWake.Dispose();
                    _dataArrived.Dispose();
                }
            }
        }
    }
}
