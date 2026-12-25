using System.Buffers.Binary;
using System.IO;
using System.Text.Json;

namespace Rewind.Preview;

// Streaming async reader for the 20-byte little-endian RWP1 binary packet stream emitted by Rewind.CaptureWorker.exe.
// The returned Payload memory reuses an internal buffer for frames up to 2 MiB and remains valid until the next ReadNextPacketAsync call.
internal sealed class VideoPacketReader
{
    internal const uint Magic = 0x31505752U; // "RWP1" little-endian
    internal const int HeaderSize = 20;
    internal const byte FlagKeyframe = 0x01;
    internal const int MaxPayloadBytes = 16 * 1024 * 1024;
    private const int MaxRetainedPayloadBytes = 2 * 1024 * 1024;
    private const int AllocationGranularity = 64 * 1024;

    private readonly byte[] _headerBuffer = new byte[HeaderSize];
    private byte[] _payloadBuffer = [];

    public async ValueTask<(ReadOnlyMemory<byte> Payload, long Pts100ns, bool IsKeyframe, MediaVideoCodec Codec)?> ReadNextPacketAsync(
        Stream stream,
        CancellationToken cancellationToken = default)
    {
        ArgumentNullException.ThrowIfNull(stream);

        int firstRead = await stream.ReadAsync(_headerBuffer.AsMemory(0, HeaderSize), cancellationToken).ConfigureAwait(false);
        if (firstRead == 0)
            return null;

        int headerRead = firstRead;
        while (headerRead < HeaderSize)
        {
            int read = await stream.ReadAsync(_headerBuffer.AsMemory(headerRead, HeaderSize - headerRead), cancellationToken).ConfigureAwait(false);
            if (read == 0)
                throw new EndOfStreamException($"Truncated RWP1 packet header: expected {HeaderSize} bytes, got {headerRead}.");
            headerRead += read;
        }

        ReadOnlySpan<byte> header = _headerBuffer;
        uint magic = BinaryPrimitives.ReadUInt32LittleEndian(header[..4]);
        if (magic != Magic)
            throw new InvalidDataException($"Invalid RWP1 packet magic: 0x{magic:X8}.");

        byte codecByte = header[4];
        if (codecByte is < (byte)MediaVideoCodec.H264 or > (byte)MediaVideoCodec.Av1)
            throw new InvalidDataException($"Unsupported RWP1 video codec: {codecByte}.");

        bool isKeyframe = (header[5] & FlagKeyframe) != 0;

        ushort reserved = BinaryPrimitives.ReadUInt16LittleEndian(header.Slice(6, 2));
        if (reserved != 0)
            throw new InvalidDataException($"Non-zero RWP1 reserved field: 0x{reserved:X4}.");

        ulong rawPts100ns = BinaryPrimitives.ReadUInt64LittleEndian(header.Slice(8, 8));
        if (rawPts100ns > long.MaxValue)
            throw new InvalidDataException($"RWP1 timestamp exceeds Int64.MaxValue: {rawPts100ns}.");

        uint payloadLength = BinaryPrimitives.ReadUInt32LittleEndian(header.Slice(16, 4));
        if (payloadLength == 0 || payloadLength > MaxPayloadBytes)
            throw new InvalidDataException($"Invalid RWP1 payload size: {payloadLength}.");

        int payloadSize = (int)payloadLength;
        byte[] buffer = RentPayloadBuffer(payloadSize);

        int payloadRead = 0;
        while (payloadRead < payloadSize)
        {
            int read = await stream.ReadAsync(buffer.AsMemory(payloadRead, payloadSize - payloadRead), cancellationToken).ConfigureAwait(false);
            if (read == 0)
                throw new EndOfStreamException($"Truncated RWP1 packet payload: expected {payloadSize} bytes, got {payloadRead}.");
            payloadRead += read;
        }

        return (buffer.AsMemory(0, payloadSize), (long)rawPts100ns, isKeyframe, (MediaVideoCodec)codecByte);
    }

    private byte[] RentPayloadBuffer(int payloadSize)
    {
        if (payloadSize > MaxRetainedPayloadBytes)
            return new byte[payloadSize];

        if (_payloadBuffer.Length < payloadSize)
        {
            int rounded = (int)Math.Min(
                MaxRetainedPayloadBytes,
                ((long)payloadSize + AllocationGranularity - 1) / AllocationGranularity * AllocationGranularity);
            _payloadBuffer = new byte[rounded];
        }

        return _payloadBuffer;
    }

    internal static async Task<bool> PumpAsync(
        VideoPacketReader reader,
        Stream video,
        Action<ReadOnlySpan<byte>, long, bool, MediaVideoCodec> onPacket,
        Action? terminateWorker = null,
        Func<Exception, Task>? onStreamError = null,
        CancellationToken cancellationToken = default)
    {
        // Drain until clean EOF or hard cancellation so graceful StopAsync() finishes flushing tail frames.
        while (!cancellationToken.IsCancellationRequested)
        {
            (ReadOnlyMemory<byte> Payload, long Pts100ns, bool IsKeyframe, MediaVideoCodec Codec)? packet;
            try
            {
                packet = await reader.ReadNextPacketAsync(video, cancellationToken).ConfigureAwait(false);
            }
            catch (Exception error) when (error is IOException or EndOfStreamException or InvalidDataException)
            {
                terminateWorker?.Invoke();
                if (onStreamError is not null)
                    await onStreamError(error).ConfigureAwait(false);
                return false;
            }
            if (packet is null)
                return true;
            var (payload, pts100ns, isKeyframe, codec) = packet.Value;
            onPacket(payload.Span, pts100ns, isKeyframe, codec);
        }
        return true;
    }

    internal static async Task<(ReadOnlyMemory<byte> Payload, long Pts100ns, bool IsKeyframe, MediaVideoCodec Codec)?> ResumeToKeyframeAsync(
        VideoPacketReader reader,
        Stream video,
        TimeSpan timeout,
        Action terminateWorker,
        Action? onKeyframe = null,
        Func<Exception, Task>? onStreamError = null,
        CancellationToken cancellationToken = default)
    {
        if (timeout <= TimeSpan.Zero)
            return null;

        using var timeoutCts = CancellationTokenSource.CreateLinkedTokenSource(cancellationToken);
        timeoutCts.CancelAfter(timeout);
        while (true)
        {
            Task<(ReadOnlyMemory<byte> Payload, long Pts100ns, bool IsKeyframe, MediaVideoCodec Codec)?> readTask =
                reader.ReadNextPacketAsync(video, timeoutCts.Token).AsTask();
            (ReadOnlyMemory<byte> Payload, long Pts100ns, bool IsKeyframe, MediaVideoCodec Codec)? packet;
            try
            {
                // Redirected stdout reads can wait in the driver until the worker exits.
                packet = await readTask.WaitAsync(timeoutCts.Token).ConfigureAwait(false);
            }
            catch (OperationCanceledException)
            {
                // Always kill the worker and observe readTask before returning/rethrowing so Process is not disposed mid-read.
                terminateWorker();
                try { await readTask.ConfigureAwait(false); }
                catch (Exception error) when (error is IOException or EndOfStreamException or InvalidDataException or ObjectDisposedException or OperationCanceledException) { }
                if (cancellationToken.IsCancellationRequested)
                    throw;
                return null;
            }
            catch (Exception error) when (error is IOException or EndOfStreamException or InvalidDataException)
            {
                terminateWorker();
                if (onStreamError is not null)
                    await onStreamError(error).ConfigureAwait(false);
                return null;
            }
            if (packet is null)
                return null;
            if (!packet.Value.IsKeyframe)
                continue;
            onKeyframe?.Invoke();
            return packet.Value;
        }
    }

    internal static bool TryRecordSkippedFrames(string line, ref long lastWorkerSkipped, ref long totalDuplicatedFrames)
    {
        if (!line.StartsWith("{\"capture\":\"progress\"", StringComparison.Ordinal))
            return false;
        try
        {
            using JsonDocument progress = JsonDocument.Parse(line);
            if (progress.RootElement.TryGetProperty("skipped", out JsonElement skippedElement) &&
                skippedElement.TryGetInt64(out long skipped) && skipped > lastWorkerSkipped)
            {
                Interlocked.Add(ref totalDuplicatedFrames, skipped - lastWorkerSkipped);
                lastWorkerSkipped = skipped;
                return true;
            }
        }
        catch (JsonException) { }
        return false;
    }
}
