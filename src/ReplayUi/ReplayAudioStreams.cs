using System.ComponentModel;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using NAudio.Wave;

namespace Rewind.Preview;

// FFmpeg декодирует небольшой движущийся участок аудио; видео обрабатывает отдельный mpv-процесс.
internal sealed class ReplayAudioStreams : IDisposable, IAsyncDisposable
{
    private const int ChannelCount = 6;
    private const int FrameBytes = ChannelCount * sizeof(float);
    private static readonly string[] AudioSourceNames = ["system", "discord", "microphone"];
    private readonly BufferedWaveProvider _buffer = new(WaveFormat.CreateIeeeFloatWaveFormat(48000, ChannelCount), TimeSpan.FromSeconds(.3));
    private readonly double[] _gains = new double[3];
    private readonly bool[] _active = new bool[3];
    private readonly SemaphoreSlim _gate = new(1);
    private readonly object _requestGate = new();
    private readonly ReplayAudioOutput _audioOutput;
    private readonly bool _ownsOutput;
    private ReplayAudioOutput.Lease? _output;
    public ReplayAudioStreams(ReplayAudioOutput? output = null)
    { _audioOutput = output ?? new ReplayAudioOutput(); _ownsOutput = output is null; }
    private Process? _decoder;
    private Task? _pump;
    private Task<string>? _errors;
    private CancellationTokenSource? _decodeCancellation, _requestCancellation;
    private Clip? _clip;
    private volatile bool _playing;
    private double _target, _pausedPosition;
    private long _playStamp;
    private int _generation;
    private int _disposed;
    public int Count => _active.Count(active => active);
    public bool HasSource(int source) => _active[source];
    public double Position => _playing ? _target + Stopwatch.GetElapsedTime(_playStamp).TotalSeconds : _pausedPosition;

    private sealed class Mixer(BufferedWaveProvider buffer, double[] gains) : ISampleProvider
    {
        private readonly ISampleProvider _source = buffer.ToSampleProvider();
        private float[] _scratch = [];
        public WaveFormat WaveFormat { get; } = WaveFormat.CreateIeeeFloatWaveFormat(48000, 2);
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
        for (int source = 0; source < 3; source++)
            _active[source] = clip.Audio.ElementAtOrDefault(source) is not null || clip.EmbeddedAudioSources?.Contains(AudioSourceNames[source]) == true || source == 0 && clip.EmbeddedSystemAudio;
        ReplayAudioOutput.Lease? previous = _output;
        _output = Count > 0 ? await _audioOutput.AcquireAsync(new Mixer(_buffer, _gains), cancellation) : null;
        previous?.Dispose();
        await SeekAsync(position, playing, cancellation);
    }
    public void SetVolume(int source, double gain) => Volatile.Write(ref _gains[source], gain);
    public void Pause()
    { if (!_playing) return; _pausedPosition = Position; _playing = false; _output?.Pause(); }
    public void Resume()
    { if (_playing) return; _target = _pausedPosition; _playStamp = Stopwatch.GetTimestamp(); _playing = true; if (Count > 0) _output?.Play(); }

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

    public async Task SeekAsync(double position, bool resume, CancellationToken cancellation = default)
    {
        int generation = Interlocked.Increment(ref _generation);
        CancellationTokenSource? request = ReplaceRequestCancellation(cancellation);
        if (request is null) return;
        bool entered = false;
        bool decoderStarted = false;
        bool succeeded = false;
        try
        {
            await _gate.WaitAsync(request.Token).ConfigureAwait(false);
            entered = true;
            await StopDecoderAsync().ConfigureAwait(false);
            request.Token.ThrowIfCancellationRequested();
            _target = _pausedPosition = Math.Max(0, position); _playing = false; _output?.Stop(); _buffer.ClearBuffer();
            if (_clip is null || Count == 0) { if (resume) Resume(); succeeded = true; return; }
            _decodeCancellation = CancellationTokenSource.CreateLinkedTokenSource(request.Token);
            _decoder = CaptureProcesses.Start(CaptureProcesses.Ffmpeg, Arguments(_clip, position));
            decoderStarted = true;
            Process decoder = _decoder; CancellationToken token = _decodeCancellation.Token;
            _errors = decoder.StandardError.ReadToEndAsync(token);
            _pump = Task.Run(async () =>
            {
                byte[] bytes = new byte[12288];
                int carry = 0;
                while (!token.IsCancellationRequested)
                {
                    while (_buffer.BufferLength - _buffer.BufferedBytes < bytes.Length)
                        await Task.Delay(20, token).ConfigureAwait(false);
                    int count = await decoder.StandardOutput.BaseStream.ReadAsync(bytes.AsMemory(carry, bytes.Length - carry), token).ConfigureAwait(false);
                    if (count == 0) break;
                    int total = carry + count;
                    int aligned = total / FrameBytes * FrameBytes;
                    if (aligned > 0) _buffer.AddSamples(bytes, 0, aligned);
                    carry = total - aligned;
                    if (carry > 0) Buffer.BlockCopy(bytes, aligned, bytes, 0, carry);
                }
            }, token);
            var timer = Stopwatch.StartNew();
            while (_buffer.BufferedDuration.TotalMilliseconds < 60)
            {
                request.Token.ThrowIfCancellationRequested();
                if (_pump.IsFaulted) await _pump.ConfigureAwait(false);
                if (_pump.IsCompleted || decoder.HasExited)
                {
                    if (decoder.HasExited && decoder.ExitCode != 0) throw new InvalidOperationException(Localization.Text("Message.CouldNotReadClipAudio") + await _errors.ConfigureAwait(false));
                    break;
                }
                if (timer.Elapsed > TimeSpan.FromSeconds(10)) throw new TimeoutException(Localization.Text("Message.ClipAudioDidNotRespond"));
                await Task.Delay(5, request.Token).ConfigureAwait(false);
            }
            if (generation == Volatile.Read(ref _generation) && resume) Resume();
            succeeded = true;
        }
        catch (OperationCanceledException) when (request.IsCancellationRequested) { }
        catch (ObjectDisposedException) when (Volatile.Read(ref _disposed) != 0) { }
        finally
        {
            if (entered)
            {
                if (decoderStarted && !succeeded)
                    await StopDecoderAsync().ConfigureAwait(false);
                try { _gate.Release(); } catch (ObjectDisposedException) { }
            }
            CompleteRequestCancellation(request);
        }
    }

    private static List<string> Arguments(Clip clip, double seconds)
    {
        var args = new List<string> { "-hide_banner", "-v", "error", "-nostdin", "-filter_complex_threads", "1" };
        var filters = new List<string>(); int inputs = 0; int videoInput = -1;
        for (int source = 0; source < 3; source++)
        {
            int ordinal = clip.EmbeddedAudioSources is string[] sources ? Array.IndexOf(sources, AudioSourceNames[source]) : source == 0 && clip.EmbeddedSystemAudio ? 0 : -1;
            string? external = clip.Audio.ElementAtOrDefault(source); string? input = null;
            if (ordinal >= 0)
            {
                if (videoInput < 0) { videoInput = inputs++; args.AddRange(["-ss", seconds.ToString("F6", CultureInfo.InvariantCulture), "-i", clip.Video]); }
                input = $"[{videoInput}:a:{ordinal}]";
            }
            else if (external is not null)
            { int index = inputs++; args.AddRange(["-ss", seconds.ToString("F6", CultureInfo.InvariantCulture), "-i", external]); input = $"[{index}:a:0]"; }
            filters.Add(input is null ? $"anullsrc=r=48000:cl=stereo[a{source}]" : input + $"aresample=48000,aformat=sample_fmts=flt:channel_layouts=stereo[a{source}]");
        }
        filters.Add("[a0][a1][a2]join=inputs=3:channel_layout=5.1:map=0.0-FL|0.1-FR|1.0-FC|1.1-LFE|2.0-BL|2.1-BR[mix]");
        args.AddRange(["-filter_complex", string.Join(';', filters), "-map", "[mix]", "-t", Math.Max(.01, clip.Duration - seconds).ToString("F6", CultureInfo.InvariantCulture), "-ar", "48000", "-ac", "6", "-c:a", "pcm_f32le", "-f", "f32le", "pipe:1"]);
        return args;
    }
    private async Task StopDecoderAsync()
    {
        CancellationTokenSource? decodeCancellation = _decodeCancellation;
        Process? decoder = _decoder;
        Task? pump = _pump;
        Task<string>? errors = _errors;
        _decodeCancellation = null;
        _decoder = null;
        _pump = null;
        _errors = null;
        try
        {
            if (decodeCancellation is not null)
            {
                try { decodeCancellation.Cancel(); } catch (ObjectDisposedException) { }
            }
            if (decoder is not null)
            {
                CaptureProcesses.TryKill(decoder);
                try { await decoder.WaitForExitAsync().ConfigureAwait(false); }
                catch (Exception error) when (error is Win32Exception or InvalidOperationException or ObjectDisposedException) { }
            }
            if (pump is not null)
            {
                try { await pump.ConfigureAwait(false); }
                catch (Exception error) when (error is OperationCanceledException or IOException or ObjectDisposedException) { }
            }
            if (errors is not null)
            {
                try { await errors.ConfigureAwait(false); }
                catch (Exception error) when (error is OperationCanceledException or IOException or ObjectDisposedException) { }
            }
        }
        finally
        {
            decoder?.Dispose();
            decodeCancellation?.Dispose();
        }
    }

    public async Task StopAsync()
    {
        if (Volatile.Read(ref _disposed) != 0) return;
        Interlocked.Increment(ref _generation);
        CancelActiveRequest();
        try { await _gate.WaitAsync().ConfigureAwait(false); }
        catch (ObjectDisposedException) { return; }
        try { _playing = false; _output?.Stop(); await StopDecoderAsync().ConfigureAwait(false); _buffer.ClearBuffer(); }
        finally { try { _gate.Release(); } catch (ObjectDisposedException) { } }
    }

    public async ValueTask DisposeAsync()
    {
        if (Interlocked.Exchange(ref _disposed, 1) != 0) return;
        Interlocked.Increment(ref _generation);
        CancelActiveRequest();
        bool acquired = false;
        try
        {
            await _gate.WaitAsync().ConfigureAwait(false);
            acquired = true;
            _playing = false;
            _output?.Stop();
            await StopDecoderAsync().ConfigureAwait(false);
            _buffer.ClearBuffer();
        }
        catch (ObjectDisposedException) { }
        finally
        {
            if (acquired) _gate.Release();
            try { _output?.Dispose(); _output = null; }
            finally
            {
                if (_ownsOutput) _audioOutput.Dispose();
                if (acquired) _gate.Dispose();
            }
        }
    }

    public void Dispose()
    {
        if (Interlocked.Exchange(ref _disposed, 1) != 0) return;
        Interlocked.Increment(ref _generation);
        CancelActiveRequest();
        bool acquired = false;
        try
        {
            try { Volatile.Read(ref _decodeCancellation)?.Cancel(); } catch (ObjectDisposedException) { }
            CaptureProcesses.TryKill(Volatile.Read(ref _decoder));
            acquired = _gate.Wait(TimeSpan.FromSeconds(2));
            if (acquired)
            {
                _playing = false;
                _output?.Stop();
                StopDecoderAsync().GetAwaiter().GetResult();
                _buffer.ClearBuffer();
            }
        }
        catch (ObjectDisposedException) { }
        finally
        {
            if (acquired) _gate.Release();
            try { _output?.Dispose(); _output = null; }
            finally
            {
                if (_ownsOutput) _audioOutput.Dispose();
                if (acquired) _gate.Dispose();
            }
        }
    }
}
