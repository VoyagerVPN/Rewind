using System.Buffers;
using System.Buffers.Binary;
using System.IO;
using System.IO.Pipes;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading.Channels;

namespace Rewind.Preview;

internal sealed class MediaWorkerAudioState : IAsyncDisposable
{
    public const int ChannelCount = 6;
    public const int SampleRate = 48000;
    public const int FrameBytes = ChannelCount * sizeof(float);
    public const int ChunkFrames = 512;
    public const int HeaderBytes = 16;
    public const int FlagData = 0;
    public const int FlagEof = 1;
    public const int FlagError = 2;

    private readonly record struct OutboundPacket(long StreamId, byte[] Buffer, int Length);

    public MediaCoreNative.AudioDecoderHandle? Decoder { get; set; }
    public NamedPipeClientStream? PcmPipe { get; private set; }
    public string? PcmPipeName { get; private set; }
    public bool IsPipeConnected => PcmPipe is { IsConnected: true } && _writerTask is { IsCompleted: false };

    private CancellationTokenSource? _decodeCancellation;
    private Task? _decodeTask;

    private CancellationTokenSource? _pipeCancellation;
    private Channel<OutboundPacket>? _outbound;
    private Task? _writerTask;
    private long _minStreamId;

    public async Task StopStreamAsync(long dropThroughStreamId)
    {
        if (dropThroughStreamId > Volatile.Read(ref _minStreamId))
            Volatile.Write(ref _minStreamId, dropThroughStreamId);

        CancellationTokenSource? cts = _decodeCancellation;
        Task? task = _decodeTask;
        _decodeCancellation = null;
        _decodeTask = null;

        if (cts is not null)
        {
            try { cts.Cancel(); } catch (ObjectDisposedException) { }
        }
        if (task is not null)
        {
            try { await task.ConfigureAwait(false); }
            catch (Exception error) when (error is OperationCanceledException or IOException or ObjectDisposedException) { }
        }
        cts?.Dispose();
    }

    public void AttachPipe(NamedPipeClientStream pipe, string pipeName, CancellationToken workerShutdown)
    {
        PcmPipe = pipe;
        PcmPipeName = pipeName;
        var pipeCts = CancellationTokenSource.CreateLinkedTokenSource(workerShutdown);
        var channel = Channel.CreateBounded<OutboundPacket>(new BoundedChannelOptions(2)
        {
            SingleReader = true,
            SingleWriter = true,
            FullMode = BoundedChannelFullMode.Wait,
        });
        _pipeCancellation = pipeCts;
        _outbound = channel;
        CancellationToken pipeToken = pipeCts.Token;
        _writerTask = Task.Run(() => WritePipeLoopAsync(pipe, channel.Reader, pipeToken), CancellationToken.None);
    }

    public void StartStream(long streamId, double? maxDurationSeconds, CancellationToken workerShutdown)
    {
        MediaCoreNative.AudioDecoderHandle? decoder = Decoder;
        Channel<OutboundPacket>? outbound = _outbound;
        if (decoder is null || outbound is null || !IsPipeConnected) return;

        Volatile.Write(ref _minStreamId, streamId);
        var decodeCts = CancellationTokenSource.CreateLinkedTokenSource(workerShutdown);
        _decodeCancellation = decodeCts;
        CancellationToken decodeToken = decodeCts.Token;
        _decodeTask = Task.Run(
            () => DecodeLoopAsync(decoder, outbound.Writer, streamId, maxDurationSeconds, decodeToken),
            CancellationToken.None);
    }

    public void CloseDecoder()
    {
        Decoder?.Dispose();
        Decoder = null;
    }

    public async Task ClosePipeAsync()
    {
        CancellationTokenSource? pipeCts = _pipeCancellation;
        Channel<OutboundPacket>? outbound = _outbound;
        Task? writerTask = _writerTask;
        NamedPipeClientStream? pipe = PcmPipe;
        _pipeCancellation = null;
        _outbound = null;
        _writerTask = null;
        PcmPipe = null;
        PcmPipeName = null;

        outbound?.Writer.TryComplete();
        if (pipeCts is not null)
        {
            try { pipeCts.Cancel(); } catch (ObjectDisposedException) { }
        }
        pipe?.Dispose();
        if (writerTask is not null)
        {
            try { await writerTask.ConfigureAwait(false); }
            catch (Exception error) when (error is OperationCanceledException or IOException or ObjectDisposedException) { }
        }
        if (outbound is not null)
        {
            while (outbound.Reader.TryRead(out OutboundPacket leftover))
                ArrayPool<byte>.Shared.Return(leftover.Buffer);
        }
        pipeCts?.Dispose();
    }

    public async ValueTask DisposeAsync()
    {
        await StopStreamAsync(long.MaxValue).ConfigureAwait(false);
        CloseDecoder();
        await ClosePipeAsync().ConfigureAwait(false);
    }

    private async Task WritePipeLoopAsync(
        NamedPipeClientStream pipe,
        ChannelReader<OutboundPacket> reader,
        CancellationToken pipeToken)
    {
        try
        {
            while (await reader.WaitToReadAsync(pipeToken).ConfigureAwait(false))
            {
                while (reader.TryRead(out OutboundPacket packet))
                {
                    try
                    {
                        if (packet.StreamId < Volatile.Read(ref _minStreamId))
                            continue;
                        // Keep each framed packet intact on the pipe; only pipe shutdown cancels WriteAsync.
                        await pipe.WriteAsync(packet.Buffer.AsMemory(0, packet.Length), pipeToken).ConfigureAwait(false);
                    }
                    finally
                    {
                        ArrayPool<byte>.Shared.Return(packet.Buffer);
                    }
                }
            }
        }
        catch (OperationCanceledException) when (pipeToken.IsCancellationRequested)
        {
        }
        catch (Exception error) when (error is IOException or ObjectDisposedException)
        {
        }
        finally
        {
            while (reader.TryRead(out OutboundPacket leftover))
                ArrayPool<byte>.Shared.Return(leftover.Buffer);
        }
    }

    private static async Task DecodeLoopAsync(
        MediaCoreNative.AudioDecoderHandle decoder,
        ChannelWriter<OutboundPacket> writer,
        long streamId,
        double? maxDurationSeconds,
        CancellationToken decodeToken)
    {
        const int maxPayloadBytes = ChunkFrames * FrameBytes;
        const int packetCapacity = HeaderBytes + maxPayloadBytes;
        long remainingFrames = maxDurationSeconds is double duration && double.IsFinite(duration) && duration > 0
            ? Math.Max(1, (long)Math.Ceiling(duration * SampleRate))
            : long.MaxValue;

        try
        {
            while (!decodeToken.IsCancellationRequested && remainingFrames > 0)
            {
                byte[] buffer = ArrayPool<byte>.Shared.Rent(packetCapacity);
                bool queued = false;
                try
                {
                    int requestFrames = (int)Math.Min(ChunkFrames, remainingFrames);
                    Span<float> floatSpan = MemoryMarshal.Cast<byte, float>(buffer.AsSpan(HeaderBytes, requestFrames * FrameBytes));
                    (MediaCoreStatus status, int frames) = decoder.ReadFrames(floatSpan);

                    if (decodeToken.IsCancellationRequested) return;

                    if (frames > 0)
                    {
                        int payloadBytes = frames * FrameBytes;
                        WriteHeader(buffer, streamId, payloadBytes, FlagData);
                        await writer.WriteAsync(new OutboundPacket(streamId, buffer, HeaderBytes + payloadBytes), decodeToken).ConfigureAwait(false);
                        queued = true;
                        remainingFrames -= frames;
                    }

                    if (status == MediaCoreStatus.Eof || remainingFrames <= 0)
                    {
                        if (decodeToken.IsCancellationRequested) return;
                        byte[] eofBuffer = ArrayPool<byte>.Shared.Rent(HeaderBytes);
                        bool eofQueued = false;
                        try
                        {
                            WriteHeader(eofBuffer, streamId, 0, FlagEof);
                            await writer.WriteAsync(new OutboundPacket(streamId, eofBuffer, HeaderBytes), decodeToken).ConfigureAwait(false);
                            eofQueued = true;
                        }
                        finally
                        {
                            if (!eofQueued) ArrayPool<byte>.Shared.Return(eofBuffer);
                        }
                        return;
                    }
                }
                finally
                {
                    if (!queued) ArrayPool<byte>.Shared.Return(buffer);
                }
            }
        }
        catch (OperationCanceledException) when (decodeToken.IsCancellationRequested)
        {
        }
        catch (ChannelClosedException)
        {
        }
        catch (Exception error)
        {
            if (decodeToken.IsCancellationRequested) return;
            byte[] messageBytes = Encoding.UTF8.GetBytes(error.Message);
            int copyBytes = Math.Min(messageBytes.Length, maxPayloadBytes);
            byte[] errBuffer = ArrayPool<byte>.Shared.Rent(HeaderBytes + copyBytes);
            bool queued = false;
            try
            {
                WriteHeader(errBuffer, streamId, copyBytes, FlagError);
                messageBytes.AsSpan(0, copyBytes).CopyTo(errBuffer.AsSpan(HeaderBytes));
                await writer.WriteAsync(new OutboundPacket(streamId, errBuffer, HeaderBytes + copyBytes), decodeToken).ConfigureAwait(false);
                queued = true;
            }
            catch (Exception sendError) when (sendError is ChannelClosedException or OperationCanceledException or ObjectDisposedException)
            {
            }
            finally
            {
                if (!queued) ArrayPool<byte>.Shared.Return(errBuffer);
            }
        }
    }

    private static void WriteHeader(byte[] packet, long streamId, int payloadBytes, int flags)
    {
        Span<byte> header = packet.AsSpan(0, HeaderBytes);
        BinaryPrimitives.WriteInt64LittleEndian(header[..8], streamId);
        BinaryPrimitives.WriteInt32LittleEndian(header.Slice(8, 4), payloadBytes);
        BinaryPrimitives.WriteInt32LittleEndian(header.Slice(12, 4), flags);
    }
}

internal static partial class MediaWorker
{
    private static async Task<MediaWorkerResponse> HandleAudioCommandAsync(
        MediaWorkerCommand command,
        MediaWorkerAudioState state,
        CancellationToken cancellation)
    {
        await state.StopStreamAsync(command.Id).ConfigureAwait(false);

        switch (command.Kind)
        {
            case "audio-open":
                return await HandleAudioOpenAsync(command, state, cancellation).ConfigureAwait(false);

            case "audio-seek":
                return HandleAudioSeek(command, state, cancellation);

            case "audio-stop":
                await state.StopStreamAsync(command.Id + 1).ConfigureAwait(false);
                state.CloseDecoder();
                return new MediaWorkerResponse(command.Id, true);

            default:
                return new MediaWorkerResponse(command.Id, false, ErrorKind: "invalid-arg", Error: $"Unknown audio command: {command.Kind}");
        }
    }

    private static async Task<MediaWorkerResponse> HandleAudioOpenAsync(
        MediaWorkerCommand command,
        MediaWorkerAudioState state,
        CancellationToken cancellation)
    {
        if (command.AudioSlots is not { Length: 3 } slots)
            return new MediaWorkerResponse(command.Id, false, ErrorKind: "invalid-arg", Error: "Exactly 3 audio slots are required.");
        if (string.IsNullOrWhiteSpace(command.PcmPipeName))
            return new MediaWorkerResponse(command.Id, false, ErrorKind: "invalid-arg", Error: "PcmPipeName is required.");

        state.CloseDecoder();

        if (FindMissingAudioSlot(slots) is string missingFile)
            throw new FileNotFoundException(Localization.Text("Message.TheReplayFileIsUnavailable"), missingFile);

        if (!string.Equals(state.PcmPipeName, command.PcmPipeName, StringComparison.Ordinal) ||
            !state.IsPipeConnected)
        {
            await state.ClosePipeAsync().ConfigureAwait(false);
            var pipe = new NamedPipeClientStream(".", command.PcmPipeName, PipeDirection.Out, PipeOptions.Asynchronous);
            try
            {
                using var connectTimeout = CancellationTokenSource.CreateLinkedTokenSource(cancellation);
                connectTimeout.CancelAfter(TimeSpan.FromSeconds(5));
                await pipe.ConnectAsync(connectTimeout.Token).ConfigureAwait(false);
                state.AttachPipe(pipe, command.PcmPipeName, cancellation);
            }
            catch
            {
                pipe.Dispose();
                throw;
            }
        }

        var nativeSlots = new (string? FilePath, int StreamOrdinal)[3];
        for (int index = 0; index < 3; index++)
        {
            nativeSlots[index] = (slots[index].File, slots[index].StreamOrdinal);
        }

        double startSeconds = command.PositionSeconds is double position && double.IsFinite(position)
            ? Math.Max(0, position)
            : 0;

        MediaCoreNative.AudioDecoderHandle? decoder = null;
        try
        {
            decoder = MediaCoreNative.Current.OpenAudioDecoder(nativeSlots);
            if (startSeconds > 0)
                decoder.Seek(startSeconds);
            state.Decoder = decoder;
            decoder = null;
        }
        catch (IOException error) when (error is not FileNotFoundException && FindMissingAudioSlot(slots) is string missingSlot)
        {
            throw new FileNotFoundException(Localization.Text("Message.TheReplayFileIsUnavailable"), missingSlot, error);
        }
        finally
        {
            decoder?.Dispose();
        }

        state.StartStream(command.Id, command.DurationSeconds, cancellation);
        return new MediaWorkerResponse(command.Id, true, PositionSeconds: startSeconds);
    }

    private static string? FindMissingAudioSlot(MediaAudioSlotDto[] slots)
    {
        for (int index = 0; index < slots.Length; index++)
        {
            string? file = slots[index].File;
            if (!string.IsNullOrEmpty(file) && !File.Exists(file))
                return file;
        }
        return null;
    }

    private static MediaWorkerResponse HandleAudioSeek(
        MediaWorkerCommand command,
        MediaWorkerAudioState state,
        CancellationToken cancellation)
    {
        if (state.Decoder is null || !state.IsPipeConnected)
            return new MediaWorkerResponse(command.Id, false, ErrorKind: "decoder-not-open", Error: "Audio decoder is not open.");
        if (command.PositionSeconds is not double position || !double.IsFinite(position))
            return new MediaWorkerResponse(command.Id, false, ErrorKind: "invalid-arg", Error: "PositionSeconds must be a finite number.");

        double targetSeconds = Math.Max(0, position);
        state.Decoder.Seek(targetSeconds);
        state.StartStream(command.Id, command.DurationSeconds, cancellation);
        return new MediaWorkerResponse(command.Id, true, PositionSeconds: targetSeconds);
    }
}
