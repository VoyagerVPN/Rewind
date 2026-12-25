using System.Buffers.Binary;
using System.IO.Pipes;
using System.Runtime.InteropServices;
using Rewind.Preview;
using Xunit;

namespace ReplayUiChecks;

public sealed class VideoPacketFramingTests
{
    private const long Over27HoursPts100ns = 28L * 3600L * 10_000_000L + 123_456_789L;

    [Theory]
    [InlineData((byte)MediaVideoCodec.H264, true)]
    [InlineData((byte)MediaVideoCodec.H264, false)]
    [InlineData((byte)MediaVideoCodec.Hevc, true)]
    [InlineData((byte)MediaVideoCodec.Hevc, false)]
    [InlineData((byte)MediaVideoCodec.Av1, true)]
    [InlineData((byte)MediaVideoCodec.Av1, false)]
    public async Task RoundTripPreservesHeaderFieldsAndPayload(byte codecValue, bool isKeyframe)
    {
        var codec = (MediaVideoCodec)codecValue;
        byte[] payload = CreatePattern(321, codecValue * 13);
        byte[] raw = BuildPacket(codec, isKeyframe, Over27HoursPts100ns, payload);

        Assert.Equal(20 + payload.Length, raw.Length);
        Assert.Equal((byte)'R', raw[0]);
        Assert.Equal((byte)'W', raw[1]);
        Assert.Equal((byte)'P', raw[2]);
        Assert.Equal((byte)'1', raw[3]);
        Assert.Equal((byte)codec, raw[4]);
        Assert.Equal(isKeyframe ? (byte)1 : (byte)0, raw[5]);
        Assert.Equal(0, raw[6]);
        Assert.Equal(0, raw[7]);

        var reader = new VideoPacketReader();
        using var stream = new MemoryStream(raw, writable: false);

        var packet = await reader.ReadNextPacketAsync(stream);
        Assert.NotNull(packet);
        Assert.Equal(codec, packet.Value.Codec);
        Assert.Equal(isKeyframe, packet.Value.IsKeyframe);
        Assert.Equal(Over27HoursPts100ns, packet.Value.Pts100ns);
        Assert.Equal(payload, packet.Value.Payload.ToArray());

        Assert.Null(await reader.ReadNextPacketAsync(stream));
    }

    [Fact]
    public async Task HandlesOneByteAndRandomChunkPartialReadsWithOver27HourTimestamps()
    {
        (MediaVideoCodec Codec, bool IsKeyframe, long Pts100ns, byte[] Payload)[] expected =
        [
            (MediaVideoCodec.H264, true, 0L, CreatePattern(17, 1)),
            (MediaVideoCodec.Hevc, false, Over27HoursPts100ns, CreatePattern(90_000, 2)),
            (MediaVideoCodec.Av1, true, long.MaxValue, CreatePattern(4_096, 3)),
        ];

        using var combined = new MemoryStream();
        foreach (var item in expected)
            combined.Write(BuildPacket(item.Codec, item.IsKeyframe, item.Pts100ns, item.Payload));
        byte[] wire = combined.ToArray();

        await AssertStreamMatchesAsync(new ChunkedReadStream(wire, _ => 1), expected);

        var random = new Random(42);
        await AssertStreamMatchesAsync(new ChunkedReadStream(wire, _ => random.Next(1, 19)), expected);
    }

    [Fact]
    public async Task ReusesBufferAcrossNormalFramesAndHandlesOversizedSpike()
    {
        byte[] smallA = CreatePattern(128, 5);
        byte[] smallB = CreatePattern(256, 11);
        byte[] spike = CreatePattern(2 * 1024 * 1024 + 64, 9);
        byte[] smallC = CreatePattern(192, 13);

        using var combined = new MemoryStream();
        combined.Write(BuildPacket(MediaVideoCodec.Hevc, true, 100L, smallA));
        combined.Write(BuildPacket(MediaVideoCodec.Hevc, false, 150L, smallB));
        combined.Write(BuildPacket(MediaVideoCodec.Hevc, false, 200L, spike));
        combined.Write(BuildPacket(MediaVideoCodec.Hevc, true, 300L, smallC));

        var reader = new VideoPacketReader();
        using var stream = new MemoryStream(combined.ToArray(), writable: false);

        var first = await reader.ReadNextPacketAsync(stream);
        Assert.NotNull(first);
        Assert.Equal(smallA, first.Value.Payload.ToArray());
        Assert.True(MemoryMarshal.TryGetArray(first.Value.Payload, out ArraySegment<byte> firstSeg));
        Assert.NotNull(firstSeg.Array);

        var second = await reader.ReadNextPacketAsync(stream);
        Assert.NotNull(second);
        Assert.Equal(smallB, second.Value.Payload.ToArray());
        Assert.True(MemoryMarshal.TryGetArray(second.Value.Payload, out ArraySegment<byte> secondSeg));
        Assert.Same(firstSeg.Array, secondSeg.Array);

        var third = await reader.ReadNextPacketAsync(stream);
        Assert.NotNull(third);
        Assert.Equal(spike, third.Value.Payload.ToArray());
        Assert.True(MemoryMarshal.TryGetArray(third.Value.Payload, out ArraySegment<byte> spikeSeg));
        Assert.NotSame(firstSeg.Array, spikeSeg.Array);

        var fourth = await reader.ReadNextPacketAsync(stream);
        Assert.NotNull(fourth);
        Assert.Equal(smallC, fourth.Value.Payload.ToArray());
        Assert.True(MemoryMarshal.TryGetArray(fourth.Value.Payload, out ArraySegment<byte> fourthSeg));
        Assert.Same(firstSeg.Array, fourthSeg.Array);
        Assert.NotSame(spikeSeg.Array, fourthSeg.Array);

        Assert.Null(await reader.ReadNextPacketAsync(stream));
    }

    [Fact]
    public async Task PumpDrainsTailFramesToEofWhileStopping()
    {
        using var server = new AnonymousPipeServerStream(PipeDirection.Out);
        using var client = new AnonymousPipeClientStream(PipeDirection.In, server.ClientSafePipeHandle);

        var received = new List<(long Pts, bool Key, MediaVideoCodec Codec, byte[] Payload)>();
        var firstReceived = new TaskCompletionSource(TaskCreationOptions.RunContinuationsAsynchronously);
        int killCount = 0;
        var reader = new VideoPacketReader();

        byte[] firstPayload = CreatePattern(1024, 1);
        byte[] tailPayload1 = CreatePattern(64 * 1024, 2);
        byte[] tailPayload2 = CreatePattern(4096, 3);

        // Represents NativeCaptureBridge._cancel remaining uncancelled while _stopping=true during graceful shutdown.
        using var hardCancel = new CancellationTokenSource();
        Task<bool> pumpTask = VideoPacketReader.PumpAsync(
            reader,
            client,
            (span, pts, key, codec) =>
            {
                received.Add((pts, key, codec, span.ToArray()));
                firstReceived.TrySetResult();
            },
            terminateWorker: () => killCount++,
            cancellationToken: hardCancel.Token);

        await server.WriteAsync(BuildPacket(MediaVideoCodec.Hevc, true, 100L, firstPayload));
        await server.FlushAsync();
        await firstReceived.Task.WaitAsync(TimeSpan.FromSeconds(2));

        // Worker flushes >64 KiB of tail frames (larger than anonymous pipe buffer) after StopAsync closes stdin, then exits.
        await server.WriteAsync(BuildPacket(MediaVideoCodec.Hevc, false, 200L, tailPayload1));
        await server.WriteAsync(BuildPacket(MediaVideoCodec.Hevc, false, 300L, tailPayload2));
        server.Dispose();

        Assert.True(await pumpTask);
        Assert.Equal(0, killCount);
        Assert.Equal(3, received.Count);
        Assert.Equal(100L, received[0].Pts);
        Assert.Equal(firstPayload, received[0].Payload);
        Assert.Equal(200L, received[1].Pts);
        Assert.Equal(tailPayload1, received[1].Payload);
        Assert.Equal(300L, received[2].Pts);
        Assert.Equal(tailPayload2, received[2].Payload);
    }

    [Fact]
    public async Task PumpKillsWorkerOnMalformedTruncatedAndIoStreamErrors()
    {
        byte[] corrupt = BuildPacket(MediaVideoCodec.H264, true, 10L, [1, 2, 3]);
        corrupt[0] = (byte)'Z';
        await AssertPumpErrorKillsWorkerAsync(new MemoryStream(corrupt, writable: false), typeof(InvalidDataException));

        byte[] truncated = BuildPacket(MediaVideoCodec.H264, true, 10L, [1, 2, 3, 4])[..22];
        await AssertPumpErrorKillsWorkerAsync(new MemoryStream(truncated, writable: false), typeof(EndOfStreamException));

        await AssertPumpErrorKillsWorkerAsync(new FailingReadStream(new IOException("pipe broken")), typeof(IOException));
    }

    [Fact]
    public async Task ResumeSkipsNonKeyframesUntilFirstValidKeyframe()
    {
        byte[] nonKey1 = CreatePattern(32, 1);
        byte[] nonKey2 = CreatePattern(48, 2);
        byte[] key = CreatePattern(64, 3);
        using var combined = new MemoryStream();
        combined.Write(BuildPacket(MediaVideoCodec.Av1, false, 10L, nonKey1));
        combined.Write(BuildPacket(MediaVideoCodec.Av1, false, 20L, nonKey2));
        combined.Write(BuildPacket(MediaVideoCodec.Av1, true, Over27HoursPts100ns, key));

        int kills = 0;
        int keyframeEvents = 0;
        var reader = new VideoPacketReader();
        using var stream = new MemoryStream(combined.ToArray(), writable: false);

        var resumed = await VideoPacketReader.ResumeToKeyframeAsync(
            reader,
            stream,
            TimeSpan.FromSeconds(2),
            terminateWorker: () => kills++,
            onKeyframe: () => keyframeEvents++);

        Assert.NotNull(resumed);
        Assert.Equal(0, kills);
        Assert.Equal(1, keyframeEvents);
        Assert.Equal(MediaVideoCodec.Av1, resumed.Value.Codec);
        Assert.True(resumed.Value.IsKeyframe);
        Assert.Equal(Over27HoursPts100ns, resumed.Value.Pts100ns);
        Assert.Equal(key, resumed.Value.Payload.ToArray());
    }

    [Fact]
    public async Task ResumeKillsWorkerAndObservesInFlightReadOnTimeoutAndCancel()
    {
        // Timeout path: blocked stdout read ignores CancellationToken until terminateWorker unblocks it.
        var timeoutStream = new UncancelableBlockedStream();
        int timeoutKills = 0;
        int timeoutKeyframes = 0;
        var timeoutResult = await VideoPacketReader.ResumeToKeyframeAsync(
            new VideoPacketReader(),
            timeoutStream,
            TimeSpan.FromMilliseconds(80),
            terminateWorker: () =>
            {
                timeoutKills++;
                timeoutStream.UnblockWithEof();
            },
            onKeyframe: () => timeoutKeyframes++);

        Assert.Null(timeoutResult);
        Assert.Equal(1, timeoutKills);
        Assert.Equal(0, timeoutKeyframes);
        Assert.True(timeoutStream.ReadObservedAfterExit);

        // External cancellation path: must kill worker and await readTask before rethrowing OperationCanceledException.
        var cancelStream = new UncancelableBlockedStream();
        int cancelKills = 0;
        int cancelKeyframes = 0;
        using var cts = new CancellationTokenSource();
        Task cancelTask = VideoPacketReader.ResumeToKeyframeAsync(
            new VideoPacketReader(),
            cancelStream,
            TimeSpan.FromSeconds(8),
            terminateWorker: () =>
            {
                cancelKills++;
                cancelStream.UnblockWithException(new IOException("worker killed"));
            },
            onKeyframe: () => cancelKeyframes++,
            cancellationToken: cts.Token);

        await cancelStream.WaitUntilEnteredAsync();
        cts.Cancel();

        await Assert.ThrowsAnyAsync<OperationCanceledException>(() => cancelTask);
        Assert.Equal(1, cancelKills);
        Assert.Equal(0, cancelKeyframes);
        Assert.True(cancelStream.ReadObservedAfterExit);

        // Corrupt frame path: kills worker, reports error, never marks recovered.
        byte[] bad = BuildPacket(MediaVideoCodec.Hevc, true, 10L, [0x42]);
        bad[4] = 99;
        int corruptKills = 0;
        int corruptKeyframes = 0;
        Exception? corruptError = null;
        var corruptResult = await VideoPacketReader.ResumeToKeyframeAsync(
            new VideoPacketReader(),
            new MemoryStream(bad, writable: false),
            TimeSpan.FromSeconds(2),
            terminateWorker: () => corruptKills++,
            onKeyframe: () => corruptKeyframes++,
            onStreamError: error =>
            {
                corruptError = error;
                return Task.CompletedTask;
            });

        Assert.Null(corruptResult);
        Assert.Equal(1, corruptKills);
        Assert.Equal(0, corruptKeyframes);
        Assert.IsType<InvalidDataException>(corruptError);
    }

    [Fact]
    public void TracksCumulativeDuplicatedFramesAcrossWorkerRestarts()
    {
        long totalDuplicated = 0;

        long worker1Skipped = 0;
        Assert.False(VideoPacketReader.TryRecordSkippedFrames("{\"capture\":\"started\",\"seconds\":0.1}", ref worker1Skipped, ref totalDuplicated));
        Assert.True(VideoPacketReader.TryRecordSkippedFrames("{\"capture\":\"progress\",\"frames\":60,\"skipped\":2}", ref worker1Skipped, ref totalDuplicated));
        Assert.Equal(2, totalDuplicated);
        Assert.True(VideoPacketReader.TryRecordSkippedFrames("{\"capture\":\"progress\",\"frames\":120,\"skipped\":5}", ref worker1Skipped, ref totalDuplicated));
        Assert.Equal(5, totalDuplicated);
        Assert.False(VideoPacketReader.TryRecordSkippedFrames("{\"capture\":\"progress\",\"frames\":180,\"skipped\":3}", ref worker1Skipped, ref totalDuplicated));
        Assert.False(VideoPacketReader.TryRecordSkippedFrames("{\"capture\":\"progress\",\"broken", ref worker1Skipped, ref totalDuplicated));
        Assert.Equal(5, totalDuplicated);

        // Simulate worker restart with a fresh per-worker counter.
        long worker2Skipped = 0;
        Assert.True(VideoPacketReader.TryRecordSkippedFrames("{\"capture\":\"progress\",\"frames\":60,\"skipped\":1}", ref worker2Skipped, ref totalDuplicated));
        Assert.Equal(6, totalDuplicated);
        Assert.True(VideoPacketReader.TryRecordSkippedFrames("{\"capture\":\"progress\",\"frames\":120,\"skipped\":4}", ref worker2Skipped, ref totalDuplicated));
        Assert.Equal(9, totalDuplicated);
    }

    [Fact]
    public async Task CleanEofOnEmptyStreamReturnsNull()
    {
        var reader = new VideoPacketReader();
        using var empty = new MemoryStream([], writable: false);
        Assert.Null(await reader.ReadNextPacketAsync(empty));
    }

    [Theory]
    [InlineData(1)]
    [InlineData(4)]
    [InlineData(19)]
    public async Task TruncatedHeaderThrowsEndOfStream(int headerBytes)
    {
        byte[] raw = BuildPacket(MediaVideoCodec.H264, true, 10L, [1, 2, 3, 4]);
        var reader = new VideoPacketReader();
        using var stream = new MemoryStream(raw[..headerBytes], writable: false);
        await Assert.ThrowsAsync<EndOfStreamException>(() => reader.ReadNextPacketAsync(stream).AsTask());
    }

    [Theory]
    [InlineData(20)]
    [InlineData(23)]
    public async Task TruncatedPayloadThrowsEndOfStream(int totalBytes)
    {
        byte[] raw = BuildPacket(MediaVideoCodec.H264, true, 10L, [1, 2, 3, 4]);
        var reader = new VideoPacketReader();
        using var stream = new MemoryStream(raw[..totalBytes], writable: false);
        await Assert.ThrowsAsync<EndOfStreamException>(() => reader.ReadNextPacketAsync(stream).AsTask());
    }

    [Fact]
    public async Task RejectsMalformedMagicCodecReservedSizeAndOverflowTimestamp()
    {
        var reader = new VideoPacketReader();

        byte[] badMagic = BuildPacket(MediaVideoCodec.H264, true, 10L, [0xAA]);
        badMagic[0] = (byte)'X';
        await AssertInvalidDataAsync(reader, badMagic);

        byte[] reversedMagic = BuildPacket(MediaVideoCodec.H264, true, 10L, [0xAA]);
        BinaryPrimitives.WriteUInt32BigEndian(reversedMagic.AsSpan(0, 4), VideoPacketReader.Magic);
        await AssertInvalidDataAsync(reader, reversedMagic);

        foreach (byte badCodec in new byte[] { 0, 4, 255 })
        {
            byte[] packet = BuildPacket(MediaVideoCodec.H264, true, 10L, [0xAA]);
            packet[4] = badCodec;
            await AssertInvalidDataAsync(reader, packet);
        }

        foreach (int reservedOffset in new[] { 6, 7 })
        {
            byte[] packet = BuildPacket(MediaVideoCodec.Hevc, false, 10L, [0xAA]);
            packet[reservedOffset] = 1;
            await AssertInvalidDataAsync(reader, packet);
        }

        foreach (uint badSize in new uint[] { 0U, (uint)VideoPacketReader.MaxPayloadBytes + 1U, uint.MaxValue })
        {
            byte[] packet = BuildPacket(MediaVideoCodec.Av1, true, 10L, [0xAA]);
            BinaryPrimitives.WriteUInt32LittleEndian(packet.AsSpan(16, 4), badSize);
            await AssertInvalidDataAsync(reader, packet);
        }

        byte[] overflowPts = BuildPacket(MediaVideoCodec.Av1, true, 0L, [0xAA]);
        BinaryPrimitives.WriteUInt64LittleEndian(overflowPts.AsSpan(8, 8), (ulong)long.MaxValue + 1UL);
        await AssertInvalidDataAsync(reader, overflowPts);
    }

    [Fact]
    public async Task AcceptsMaximumAllowedPayloadSize()
    {
        byte[] payload = new byte[VideoPacketReader.MaxPayloadBytes];
        payload[0] = 0x5A;
        payload[^1] = 0xC3;
        byte[] raw = BuildPacket(MediaVideoCodec.Av1, true, Over27HoursPts100ns, payload);

        var reader = new VideoPacketReader();
        using var stream = new MemoryStream(raw, writable: false);
        var packet = await reader.ReadNextPacketAsync(stream);

        Assert.NotNull(packet);
        Assert.Equal(MediaVideoCodec.Av1, packet.Value.Codec);
        Assert.Equal(VideoPacketReader.MaxPayloadBytes, packet.Value.Payload.Length);
        Assert.Equal(0x5A, packet.Value.Payload.Span[0]);
        Assert.Equal(0xC3, packet.Value.Payload.Span[^1]);
        Assert.Null(await reader.ReadNextPacketAsync(stream));
    }

    [Fact]
    public async Task HonorsCancellationToken()
    {
        byte[] raw = BuildPacket(MediaVideoCodec.H264, true, 10L, [1, 2, 3]);
        using var cts = new CancellationTokenSource();
        cts.Cancel();

        var reader = new VideoPacketReader();
        using var stream = new MemoryStream(raw, writable: false);
        await Assert.ThrowsAnyAsync<OperationCanceledException>(() => reader.ReadNextPacketAsync(stream, cts.Token).AsTask());
    }

    private static async Task AssertPumpErrorKillsWorkerAsync(Stream stream, Type expectedErrorType)
    {
        int kills = 0;
        Exception? captured = null;
        bool clean = await VideoPacketReader.PumpAsync(
            new VideoPacketReader(),
            stream,
            (_, _, _, _) => { },
            terminateWorker: () => kills++,
            onStreamError: error =>
            {
                captured = error;
                return Task.CompletedTask;
            });

        Assert.False(clean);
        Assert.Equal(1, kills);
        Assert.IsType(expectedErrorType, captured);
    }

    private sealed class FailingReadStream(Exception failure) : Stream
    {
        public override bool CanRead => true;
        public override bool CanSeek => false;
        public override bool CanWrite => false;
        public override long Length => throw new NotSupportedException();
        public override long Position
        {
            get => throw new NotSupportedException();
            set => throw new NotSupportedException();
        }

        public override ValueTask<int> ReadAsync(Memory<byte> buffer, CancellationToken cancellationToken = default) =>
            ValueTask.FromException<int>(failure);

        public override int Read(byte[] buffer, int offset, int count) => throw new NotSupportedException();
        public override void Flush() => throw new NotSupportedException();
        public override long Seek(long offset, SeekOrigin origin) => throw new NotSupportedException();
        public override void SetLength(long value) => throw new NotSupportedException();
        public override void Write(byte[] buffer, int offset, int count) => throw new NotSupportedException();
    }

    private sealed class UncancelableBlockedStream : Stream
    {
        private readonly TaskCompletionSource _entered = new(TaskCreationOptions.RunContinuationsAsynchronously);
        private readonly TaskCompletionSource<int> _release = new(TaskCreationOptions.RunContinuationsAsynchronously);
        public bool ReadObservedAfterExit { get; private set; }

        public Task WaitUntilEnteredAsync() => _entered.Task;
        public void UnblockWithEof() => _release.TrySetResult(0);
        public void UnblockWithException(Exception error) => _release.TrySetException(error);

        public override bool CanRead => true;
        public override bool CanSeek => false;
        public override bool CanWrite => false;
        public override long Length => throw new NotSupportedException();
        public override long Position
        {
            get => throw new NotSupportedException();
            set => throw new NotSupportedException();
        }

        public override async ValueTask<int> ReadAsync(Memory<byte> buffer, CancellationToken cancellationToken = default)
        {
            _entered.TrySetResult();
            try
            {
                return await _release.Task.ConfigureAwait(false);
            }
            finally
            {
                await Task.Delay(25, CancellationToken.None).ConfigureAwait(false);
                ReadObservedAfterExit = true;
            }
        }

        public override int Read(byte[] buffer, int offset, int count) => throw new NotSupportedException();
        public override void Flush() => throw new NotSupportedException();
        public override long Seek(long offset, SeekOrigin origin) => throw new NotSupportedException();
        public override void SetLength(long value) => throw new NotSupportedException();
        public override void Write(byte[] buffer, int offset, int count) => throw new NotSupportedException();
    }

    private static async Task AssertInvalidDataAsync(VideoPacketReader reader, byte[] raw)
    {
        using var stream = new MemoryStream(raw, writable: false);
        await Assert.ThrowsAsync<InvalidDataException>(() => reader.ReadNextPacketAsync(stream).AsTask());
    }

    private static async Task AssertStreamMatchesAsync(
        Stream stream,
        IReadOnlyList<(MediaVideoCodec Codec, bool IsKeyframe, long Pts100ns, byte[] Payload)> expected)
    {
        var reader = new VideoPacketReader();
        foreach (var item in expected)
        {
            var packet = await reader.ReadNextPacketAsync(stream);
            Assert.NotNull(packet);
            Assert.Equal(item.Codec, packet.Value.Codec);
            Assert.Equal(item.IsKeyframe, packet.Value.IsKeyframe);
            Assert.Equal(item.Pts100ns, packet.Value.Pts100ns);
            Assert.Equal(item.Payload, packet.Value.Payload.ToArray());
        }

        Assert.Null(await reader.ReadNextPacketAsync(stream));
    }

    private static byte[] BuildPacket(MediaVideoCodec codec, bool isKeyframe, long pts100ns, ReadOnlySpan<byte> payload)
    {
        byte[] buffer = new byte[VideoPacketReader.HeaderSize + payload.Length];
        BinaryPrimitives.WriteUInt32LittleEndian(buffer.AsSpan(0, 4), VideoPacketReader.Magic);
        buffer[4] = (byte)codec;
        buffer[5] = isKeyframe ? VideoPacketReader.FlagKeyframe : (byte)0;
        BinaryPrimitives.WriteUInt16LittleEndian(buffer.AsSpan(6, 2), 0);
        BinaryPrimitives.WriteUInt64LittleEndian(buffer.AsSpan(8, 8), (ulong)pts100ns);
        BinaryPrimitives.WriteUInt32LittleEndian(buffer.AsSpan(16, 4), (uint)payload.Length);
        payload.CopyTo(buffer.AsSpan(VideoPacketReader.HeaderSize));
        return buffer;
    }

    private static byte[] CreatePattern(int length, int seed)
    {
        byte[] data = new byte[length];
        for (int i = 0; i < length; i++)
            data[i] = (byte)((i * 31 + seed) & 0xff);
        return data;
    }

    private sealed class ChunkedReadStream(byte[] data, Func<int, int> nextChunkSize) : Stream
    {
        private int _position;

        public override bool CanRead => true;
        public override bool CanSeek => false;
        public override bool CanWrite => false;
        public override long Length => data.Length;
        public override long Position
        {
            get => _position;
            set => throw new NotSupportedException();
        }

        public override async ValueTask<int> ReadAsync(Memory<byte> buffer, CancellationToken cancellationToken = default)
        {
            cancellationToken.ThrowIfCancellationRequested();
            await Task.Yield();
            int remaining = data.Length - _position;
            if (remaining <= 0)
                return 0;

            int count = Math.Min(remaining, Math.Min(buffer.Length, nextChunkSize(remaining)));
            data.AsMemory(_position, count).CopyTo(buffer);
            _position += count;
            return count;
        }

        public override int Read(byte[] buffer, int offset, int count) =>
            throw new NotSupportedException("VideoPacketReader must use async reads.");

        public override void Flush() => throw new NotSupportedException();
        public override long Seek(long offset, SeekOrigin origin) => throw new NotSupportedException();
        public override void SetLength(long value) => throw new NotSupportedException();
        public override void Write(byte[] buffer, int offset, int count) => throw new NotSupportedException();
    }
}
