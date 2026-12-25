using System.ComponentModel;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;

namespace Rewind.Preview;

internal enum MediaCoreStatus
{
    Ok = 0,
    Eof = 1,
    InvalidArg = -1,
    Io = -2,
    Format = -3,
    Codec = -4,
    NoFrames = -5,
    NotImplemented = -6,
    Internal = -7
}

internal enum MediaVideoCodec
{
    H264 = 1,
    Hevc = 2,
    Av1 = 3
}

internal readonly record struct MediaProbeNativeResult(int DecodedFrames, double FirstFrameSeconds);

internal readonly record struct MediaClipNativeInfo(int Width, int Height, double Fps, double DurationSeconds, int AudioStreamCount, bool ThumbnailWritten);

internal readonly record struct MuxerVideoTrackSpec(MediaVideoCodec Codec, int Width, int Height, int Fps, int SegmentSeconds, string SegmentDirectory);

internal readonly record struct MuxerAudioTrackSpec(int SourceSlot, string Name, int Bitrate = 192_000);

internal readonly record struct ClosedSegmentNativeInfo(int TrackIndex, int Sequence, double StartSeconds, double EndSeconds, long Bytes, string Path);

internal readonly record struct MuxerNativeStats(ulong EncodedVideoFrames, ulong EncodedAudioFrames, double LatestMediaSeconds);

internal readonly record struct RemuxNativeResult(double DurationSeconds, int Width, int Height, double AvgFps, int AudioStreamCount, long InputBytes, long OutputBytes, bool HeaderReserved);

// Нативная обёртка Rewind.MediaCore.dll (LGPL-3.0 libav*).
// Операции над ненадёжными пользовательскими файлами вызываются только из изолированных worker-процессов;
// муксинг и ремуксинг собственных сегментов записи работают напрямую в процессе записи.
internal sealed partial class MediaCoreNative
{
    private const uint LoadLibrarySearchDllLoadDir = 0x00000100;
    private const uint LoadLibrarySearchDefaultDirs = 0x00001000;
    private const int ErrorBufferCapacity = 1024;
    private static readonly Lazy<MediaCoreNative> Instance = new(() => new MediaCoreNative());

    private readonly nint _library;
    private readonly VersionDelegate _version;
    private readonly FfmpegVersionsDelegate _ffmpegVersions;
    private readonly AudioOpenDelegate _audioOpen;
    private readonly AudioSeekDelegate _audioSeek;
    private readonly AudioReadDelegate _audioRead;
    private readonly AudioCloseDelegate _audioClose;
    private readonly ProbeVideoDelegate _probeVideo;
    private readonly InspectClipDelegate _inspectClip;
    private readonly MuxerCreateDelegate _muxerCreate;
    private readonly MuxerPushAudioDelegate _muxerPushAudio;
    private readonly MuxerPushVideoDelegate _muxerPushVideo;
    private readonly MuxerGetStatsDelegate _muxerGetStats;
    private readonly MuxerFinishDelegate _muxerFinish;
    private readonly MuxerCloseDelegate _muxerClose;
    private readonly RemuxSegmentsDelegate _remuxSegments;

    public static MediaCoreNative Current => Instance.Value;

    public static bool IsAvailable()
    {
        try
        {
            return File.Exists(ResolveLibraryPath());
        }
        catch (Exception error) when (error is IOException or UnauthorizedAccessException or ArgumentException)
        {
            return false;
        }
    }

    private static string ResolveLibraryPath()
    {
        string? overridePath = Environment.GetEnvironmentVariable("REWIND_MEDIACORE_DLL");
        if (!string.IsNullOrWhiteSpace(overridePath) && Path.IsPathFullyQualified(overridePath))
            return overridePath;
        return Path.Combine(AppContext.BaseDirectory, "media", "Rewind.MediaCore.dll");
    }

    private MediaCoreNative()
    {
        string dllPath = ResolveLibraryPath();
        if (!File.Exists(dllPath))
            throw new FileNotFoundException("Rewind.MediaCore.dll was not found.", dllPath);

        _library = LoadLibraryExW(dllPath, 0, LoadLibrarySearchDllLoadDir | LoadLibrarySearchDefaultDirs);
        if (_library == 0)
            throw new Win32Exception(Marshal.GetLastWin32Error(), $"Could not load {dllPath}");

        try
        {
            _version = Bind<VersionDelegate>("rewind_media_version");
            _ffmpegVersions = Bind<FfmpegVersionsDelegate>("rewind_media_ffmpeg_versions");
            _audioOpen = Bind<AudioOpenDelegate>("rewind_audio_decoder_open");
            _audioSeek = Bind<AudioSeekDelegate>("rewind_audio_decoder_seek");
            _audioRead = Bind<AudioReadDelegate>("rewind_audio_decoder_read_frames");
            _audioClose = Bind<AudioCloseDelegate>("rewind_audio_decoder_close");
            _probeVideo = Bind<ProbeVideoDelegate>("rewind_media_probe_video");
            _inspectClip = Bind<InspectClipDelegate>("rewind_media_inspect_clip");
            _muxerCreate = Bind<MuxerCreateDelegate>("rewind_muxer_create");
            _muxerPushAudio = Bind<MuxerPushAudioDelegate>("rewind_muxer_push_audio_pcm");
            _muxerPushVideo = Bind<MuxerPushVideoDelegate>("rewind_muxer_push_video_packet");
            _muxerGetStats = Bind<MuxerGetStatsDelegate>("rewind_muxer_get_stats");
            _muxerFinish = Bind<MuxerFinishDelegate>("rewind_muxer_finish");
            _muxerClose = Bind<MuxerCloseDelegate>("rewind_muxer_close");
            _remuxSegments = Bind<RemuxSegmentsDelegate>("rewind_remux_segments");

            int abi = _version();
            if (abi != 2)
                throw new InvalidOperationException($"Unsupported Rewind.MediaCore ABI version: {abi}");
        }
        catch
        {
            FreeLibrary(_library);
            throw;
        }
    }

    private T Bind<T>(string exportName) where T : Delegate =>
        Marshal.GetDelegateForFunctionPointer<T>(NativeLibrary.GetExport(_library, exportName));

    public int GetVersion() => _version();

    public (uint AvUtil, uint AvCodec, uint AvFormat, uint SwResample, uint SwScale) GetFfmpegVersions()
    {
        int status = _ffmpegVersions(out uint avu, out uint avc, out uint avf, out uint swr, out uint sws);
        if (status != (int)MediaCoreStatus.Ok)
            throw new InvalidOperationException($"rewind_media_ffmpeg_versions failed ({status}).");
        return (avu, avc, avf, swr, sws);
    }

    public AudioDecoderHandle OpenAudioDecoder(ReadOnlySpan<(string? FilePath, int StreamOrdinal)> sources)
    {
        if (sources.Length != 3) throw new ArgumentException("Exactly 3 audio slots are required.", nameof(sources));
        nint[] allocatedPaths = new nint[3];
        var specs = new NativeAudioSourceSpec[3];
        byte[] errorBuffer = new byte[ErrorBufferCapacity];
        try
        {
            for (int index = 0; index < 3; index++)
            {
                string? path = sources[index].FilePath;
                if (!string.IsNullOrEmpty(path))
                    allocatedPaths[index] = Marshal.StringToCoTaskMemUTF8(path);
                specs[index] = new NativeAudioSourceSpec { FileUtf8 = allocatedPaths[index], AudioStreamOrdinal = sources[index].StreamOrdinal };
            }
            int status = _audioOpen(specs, out nint handle, errorBuffer, errorBuffer.Length);
            ThrowOnFailure(status, errorBuffer, "Audio decoder open failed");
            return new AudioDecoderHandle(this, handle);
        }
        finally
        {
            foreach (nint ptr in allocatedPaths)
                if (ptr != 0) Marshal.FreeCoTaskMem(ptr);
        }
    }

    internal void SeekAudioDecoder(nint handle, double positionSeconds)
    {
        byte[] errorBuffer = new byte[ErrorBufferCapacity];
        int status = _audioSeek(handle, positionSeconds, errorBuffer, errorBuffer.Length);
        ThrowOnFailure(status, errorBuffer, "Audio decoder seek failed");
    }

    internal (MediaCoreStatus Status, int Frames) ReadAudioFrames(nint handle, Span<float> interleaved6Ch)
    {
        int maxFrames = interleaved6Ch.Length / 6;
        if (maxFrames <= 0) return (MediaCoreStatus.Ok, 0);
        byte[] errorBuffer = new byte[ErrorBufferCapacity];
        int status;
        int frames;
        unsafe
        {
            fixed (float* dst = interleaved6Ch)
            {
                status = _audioRead(handle, dst, maxFrames, out frames, errorBuffer, errorBuffer.Length);
            }
        }
        if (status == (int)MediaCoreStatus.Eof)
            return (MediaCoreStatus.Eof, frames);
        ThrowOnFailure(status, errorBuffer, "Audio decoder read failed");
        return (MediaCoreStatus.Ok, frames);
    }

    internal void CloseAudioDecoder(nint handle)
    {
        if (handle != 0) _audioClose(handle);
    }

    public MediaProbeNativeResult ProbeVideo(string filePath, double positionSeconds, double windowSeconds = 0.5)
    {
        byte[] errorBuffer = new byte[ErrorBufferCapacity];
        nint pathPtr = Marshal.StringToCoTaskMemUTF8(filePath);
        try
        {
            int status = _probeVideo(pathPtr, positionSeconds, windowSeconds, out NativeProbeResult native, errorBuffer, errorBuffer.Length);
            ThrowOnFailure(status, errorBuffer, "Video probe failed");
            return new MediaProbeNativeResult(native.DecodedFrames, native.FirstFrameSeconds);
        }
        finally
        {
            if (pathPtr != 0) Marshal.FreeCoTaskMem(pathPtr);
        }
    }

    public MediaClipNativeInfo InspectClip(string filePath, string? thumbnailJpgPath, int maxThumbnailWidth = 480)
    {
        byte[] errorBuffer = new byte[ErrorBufferCapacity];
        nint filePtr = Marshal.StringToCoTaskMemUTF8(filePath);
        nint thumbPtr = string.IsNullOrWhiteSpace(thumbnailJpgPath) ? 0 : Marshal.StringToCoTaskMemUTF8(thumbnailJpgPath);
        try
        {
            int status = _inspectClip(filePtr, thumbPtr, maxThumbnailWidth, out NativeClipInfo native, errorBuffer, errorBuffer.Length);
            ThrowOnFailure(status, errorBuffer, "Clip inspect failed");
            return new MediaClipNativeInfo(native.Width, native.Height, native.Fps, native.DurationSeconds, native.AudioStreamCount, native.ThumbnailWritten != 0);
        }
        finally
        {
            if (thumbPtr != 0) Marshal.FreeCoTaskMem(thumbPtr);
            if (filePtr != 0) Marshal.FreeCoTaskMem(filePtr);
        }
    }

    public SegmentMuxerHandle CreateSegmentMuxer(
        IReadOnlyList<MuxerVideoTrackSpec> videoTracks,
        IReadOnlyList<MuxerAudioTrackSpec> audioTracks,
        Action<ClosedSegmentNativeInfo>? onSegmentClosed)
    {
        if (videoTracks.Count == 0)
            throw new ArgumentException("At least one video track is required.", nameof(videoTracks));

        var nativeVideos = new NativeMuxerVideoTrackSpec[videoTracks.Count];
        var nativeAudios = audioTracks.Count > 0 ? new NativeMuxerAudioTrackSpec[audioTracks.Count] : [];
        var allocations = new List<nint>(videoTracks.Count + audioTracks.Count);
        byte[] errorBuffer = new byte[ErrorBufferCapacity];

        NativeSegmentClosedCallback? callbackDelegate = null;
        nint callbackPtr = 0;
        if (onSegmentClosed is not null)
        {
            unsafe
            {
                callbackDelegate = (NativeClosedSegmentInfo* segment, nint _) =>
                {
                    if (segment == null) return;
                    try
                    {
                        string path = segment->PathUtf8 != 0 ? Marshal.PtrToStringUTF8(segment->PathUtf8) ?? "" : "";
                        onSegmentClosed(new ClosedSegmentNativeInfo(
                            segment->TrackIndex,
                            segment->Sequence,
                            segment->StartSeconds,
                            segment->EndSeconds,
                            segment->Bytes,
                            path));
                    }
                    catch
                    {
                        // Исключение C# не должно пересекать границу нативного вызова extern "C".
                    }
                };
            }
            callbackPtr = Marshal.GetFunctionPointerForDelegate(callbackDelegate);
        }

        try
        {
            for (int index = 0; index < videoTracks.Count; index++)
            {
                MuxerVideoTrackSpec spec = videoTracks[index];
                nint dirPtr = Marshal.StringToCoTaskMemUTF8(spec.SegmentDirectory);
                allocations.Add(dirPtr);
                nativeVideos[index] = new NativeMuxerVideoTrackSpec
                {
                    Codec = (int)spec.Codec,
                    Width = spec.Width,
                    Height = spec.Height,
                    Fps = spec.Fps,
                    SegmentSeconds = spec.SegmentSeconds,
                    SegmentDirUtf8 = dirPtr,
                };
            }
            for (int index = 0; index < audioTracks.Count; index++)
            {
                MuxerAudioTrackSpec spec = audioTracks[index];
                nint namePtr = Marshal.StringToCoTaskMemUTF8(spec.Name);
                allocations.Add(namePtr);
                nativeAudios[index] = new NativeMuxerAudioTrackSpec
                {
                    SourceSlot = spec.SourceSlot,
                    NameUtf8 = namePtr,
                    Bitrate = spec.Bitrate,
                };
            }

            int status = _muxerCreate(
                nativeVideos,
                nativeVideos.Length,
                nativeAudios.Length > 0 ? nativeAudios : null,
                nativeAudios.Length,
                callbackPtr,
                0,
                out nint handle,
                errorBuffer,
                errorBuffer.Length);
            ThrowOnFailure(status, errorBuffer, "Segment muxer create failed");
            return new SegmentMuxerHandle(this, handle, callbackDelegate);
        }
        finally
        {
            foreach (nint ptr in allocations)
                if (ptr != 0) Marshal.FreeCoTaskMem(ptr);
        }
    }

    internal void PushMuxerAudioPcm(nint handle, ReadOnlySpan<float> interleaved6Ch, int frameCount, long pts48kHz)
    {
        if (frameCount <= 0) return;
        if (interleaved6Ch.Length < frameCount * 6)
            throw new ArgumentException("Audio buffer is smaller than frameCount * 6.", nameof(interleaved6Ch));
        byte[] errorBuffer = new byte[ErrorBufferCapacity];
        int status;
        unsafe
        {
            fixed (float* src = interleaved6Ch)
            {
                status = _muxerPushAudio(handle, src, frameCount, pts48kHz, errorBuffer, errorBuffer.Length);
            }
        }
        ThrowOnFailure(status, errorBuffer, "Segment muxer push audio failed");
    }

    internal void PushMuxerVideoPacket(nint handle, int trackIndex, ReadOnlySpan<byte> payload, long pts100ns, bool isKeyframe)
    {
        if (payload.IsEmpty) return;
        byte[] errorBuffer = new byte[ErrorBufferCapacity];
        int status;
        unsafe
        {
            fixed (byte* src = payload)
            {
                status = _muxerPushVideo(handle, trackIndex, src, payload.Length, pts100ns, isKeyframe ? 1 : 0, errorBuffer, errorBuffer.Length);
            }
        }
        ThrowOnFailure(status, errorBuffer, "Segment muxer push video failed");
    }

    internal MuxerNativeStats GetMuxerStats(nint handle)
    {
        int status = _muxerGetStats(handle, out NativeMuxerStats stats);
        if (status != (int)MediaCoreStatus.Ok)
            throw new InvalidOperationException($"rewind_muxer_get_stats failed ({status}).");
        return new MuxerNativeStats(stats.EncodedVideoFrames, stats.EncodedAudioFrames, stats.LatestMediaSeconds);
    }

    internal void FinishMuxer(nint handle)
    {
        byte[] errorBuffer = new byte[ErrorBufferCapacity];
        int status = _muxerFinish(handle, errorBuffer, errorBuffer.Length);
        ThrowOnFailure(status, errorBuffer, "Segment muxer finish failed");
    }

    internal void CloseMuxer(nint handle)
    {
        if (handle != 0) _muxerClose(handle);
    }

    public RemuxNativeResult RemuxSegments(
        IReadOnlyList<string> segmentPaths,
        string destinationMp4Path,
        double targetDurationSeconds,
        string? comment,
        IReadOnlyList<string> audioTrackNames,
        long reserveMoovBytes)
    {
        if (segmentPaths.Count == 0)
            throw new ArgumentException("At least one segment path is required.", nameof(segmentPaths));

        var segmentPtrs = new nint[segmentPaths.Count];
        var audioNamePtrs = audioTrackNames.Count > 0 ? new nint[audioTrackNames.Count] : [];
        nint destPtr = 0;
        nint commentPtr = 0;
        byte[] errorBuffer = new byte[ErrorBufferCapacity];
        try
        {
            for (int index = 0; index < segmentPaths.Count; index++)
                segmentPtrs[index] = Marshal.StringToCoTaskMemUTF8(segmentPaths[index]);
            for (int index = 0; index < audioTrackNames.Count; index++)
                audioNamePtrs[index] = Marshal.StringToCoTaskMemUTF8(audioTrackNames[index]);
            destPtr = Marshal.StringToCoTaskMemUTF8(destinationMp4Path);
            if (!string.IsNullOrEmpty(comment))
                commentPtr = Marshal.StringToCoTaskMemUTF8(comment);

            int status = _remuxSegments(
                segmentPtrs,
                segmentPtrs.Length,
                destPtr,
                targetDurationSeconds,
                commentPtr,
                audioNamePtrs.Length > 0 ? audioNamePtrs : null,
                audioNamePtrs.Length,
                reserveMoovBytes,
                out NativeRemuxResult native,
                errorBuffer,
                errorBuffer.Length);
            ThrowOnFailure(status, errorBuffer, "Segment remux failed");
            return new RemuxNativeResult(
                native.DurationSeconds,
                native.Width,
                native.Height,
                native.AvgFps,
                native.AudioStreamCount,
                native.InputBytes,
                native.OutputBytes,
                native.HeaderReserved != 0);
        }
        finally
        {
            if (commentPtr != 0) Marshal.FreeCoTaskMem(commentPtr);
            if (destPtr != 0) Marshal.FreeCoTaskMem(destPtr);
            foreach (nint ptr in audioNamePtrs)
                if (ptr != 0) Marshal.FreeCoTaskMem(ptr);
            foreach (nint ptr in segmentPtrs)
                if (ptr != 0) Marshal.FreeCoTaskMem(ptr);
        }
    }

    private static void ThrowOnFailure(int status, byte[] errorBuffer, string fallback)
    {
        if (status == (int)MediaCoreStatus.Ok) return;
        int length = Array.IndexOf(errorBuffer, (byte)0);
        if (length < 0) length = errorBuffer.Length;
        string detail = length > 0 ? Encoding.UTF8.GetString(errorBuffer, 0, length) : $"{fallback} (status={status})";
        switch ((MediaCoreStatus)status)
        {
            case MediaCoreStatus.NotImplemented:
                throw new NotSupportedException(detail);
            case MediaCoreStatus.Io:
                throw new IOException(detail);
            case MediaCoreStatus.Format:
            case MediaCoreStatus.Codec:
            case MediaCoreStatus.NoFrames:
                throw new InvalidDataException(detail);
            case MediaCoreStatus.InvalidArg:
                throw new ArgumentException(detail);
            default:
                throw new InvalidOperationException(detail);
        }
    }

    internal sealed class AudioDecoderHandle : IDisposable
    {
        private readonly MediaCoreNative _native;
        private nint _handle;

        internal AudioDecoderHandle(MediaCoreNative native, nint handle)
        {
            _native = native;
            _handle = handle;
        }

        public void Seek(double positionSeconds)
        {
            nint handle = Volatile.Read(ref _handle);
            ObjectDisposedException.ThrowIf(handle == 0, this);
            _native.SeekAudioDecoder(handle, positionSeconds);
        }

        public (MediaCoreStatus Status, int Frames) ReadFrames(Span<float> interleaved6Ch)
        {
            nint handle = Volatile.Read(ref _handle);
            ObjectDisposedException.ThrowIf(handle == 0, this);
            return _native.ReadAudioFrames(handle, interleaved6Ch);
        }

        public void Dispose()
        {
            nint handle = Interlocked.Exchange(ref _handle, 0);
            if (handle != 0) _native.CloseAudioDecoder(handle);
        }
    }

    internal sealed class SegmentMuxerHandle : IDisposable
    {
        private readonly MediaCoreNative _native;
        private readonly NativeSegmentClosedCallback? _callbackKeepAlive;
        private nint _handle;

        internal SegmentMuxerHandle(MediaCoreNative native, nint handle, NativeSegmentClosedCallback? callbackKeepAlive)
        {
            _native = native;
            _handle = handle;
            _callbackKeepAlive = callbackKeepAlive;
        }

        public void PushAudioPcm(ReadOnlySpan<float> interleaved6Ch, int frameCount, long pts48kHz)
        {
            nint handle = Volatile.Read(ref _handle);
            ObjectDisposedException.ThrowIf(handle == 0, this);
            _native.PushMuxerAudioPcm(handle, interleaved6Ch, frameCount, pts48kHz);
        }

        public void PushVideoPacket(int trackIndex, ReadOnlySpan<byte> payload, long pts100ns, bool isKeyframe)
        {
            nint handle = Volatile.Read(ref _handle);
            ObjectDisposedException.ThrowIf(handle == 0, this);
            _native.PushMuxerVideoPacket(handle, trackIndex, payload, pts100ns, isKeyframe);
        }

        public MuxerNativeStats GetStats()
        {
            nint handle = Volatile.Read(ref _handle);
            ObjectDisposedException.ThrowIf(handle == 0, this);
            return _native.GetMuxerStats(handle);
        }

        public void Finish()
        {
            nint handle = Volatile.Read(ref _handle);
            ObjectDisposedException.ThrowIf(handle == 0, this);
            _native.FinishMuxer(handle);
        }

        public void Dispose()
        {
            nint handle = Interlocked.Exchange(ref _handle, 0);
            if (handle != 0) _native.CloseMuxer(handle);
            GC.KeepAlive(_callbackKeepAlive);
        }
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct NativeMuxerAudioTrackSpec
    {
        public int SourceSlot;
        public nint NameUtf8;
        public int Bitrate;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct NativeMuxerVideoTrackSpec
    {
        public int Codec;
        public int Width;
        public int Height;
        public int Fps;
        public int SegmentSeconds;
        public nint SegmentDirUtf8;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct NativeClosedSegmentInfo
    {
        public int TrackIndex;
        public int Sequence;
        public double StartSeconds;
        public double EndSeconds;
        public long Bytes;
        public nint PathUtf8;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct NativeMuxerStats
    {
        public ulong EncodedVideoFrames;
        public ulong EncodedAudioFrames;
        public double LatestMediaSeconds;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct NativeRemuxResult
    {
        public double DurationSeconds;
        public int Width;
        public int Height;
        public double AvgFps;
        public int AudioStreamCount;
        public long InputBytes;
        public long OutputBytes;
        public int HeaderReserved;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct NativeAudioSourceSpec
    {
        public nint FileUtf8;
        public int AudioStreamOrdinal;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct NativeProbeResult
    {
        public int DecodedFrames;
        public double FirstFrameSeconds;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct NativeClipInfo
    {
        public int Width;
        public int Height;
        public double Fps;
        public double DurationSeconds;
        public int AudioStreamCount;
        public int ThumbnailWritten;
    }

    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate int VersionDelegate();

    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate int FfmpegVersionsDelegate(out uint avu, out uint avc, out uint avf, out uint swr, out uint sws);

    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate int AudioOpenDelegate([In] NativeAudioSourceSpec[] sources, out nint outDecoder, [Out] byte[] errorBuf, int errorBufSize);

    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate int AudioSeekDelegate(nint decoder, double positionSeconds, [Out] byte[] errorBuf, int errorBufSize);

    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private unsafe delegate int AudioReadDelegate(nint decoder, float* outInterleaved6Ch, int maxFrames, out int outFrames, [Out] byte[] errorBuf, int errorBufSize);

    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate void AudioCloseDelegate(nint decoder);

    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate int ProbeVideoDelegate(nint fileUtf8, double positionSeconds, double windowSeconds, out NativeProbeResult outResult, [Out] byte[] errorBuf, int errorBufSize);

    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate int InspectClipDelegate(nint fileUtf8, nint thumbnailJpgUtf8, int maxThumbnailWidth, out NativeClipInfo outInfo, [Out] byte[] errorBuf, int errorBufSize);

    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    internal unsafe delegate void NativeSegmentClosedCallback(NativeClosedSegmentInfo* segment, nint userData);

    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate int MuxerCreateDelegate(
        [In] NativeMuxerVideoTrackSpec[] videoTracks,
        int videoTrackCount,
        [In] NativeMuxerAudioTrackSpec[]? audioTracks,
        int audioTrackCount,
        nint onSegmentClosed,
        nint callbackUserData,
        out nint outMuxer,
        [Out] byte[] errorBuf,
        int errorBufSize);

    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private unsafe delegate int MuxerPushAudioDelegate(
        nint muxer,
        float* interleaved6Ch,
        int frameCount,
        long pts48kHz,
        [Out] byte[] errorBuf,
        int errorBufSize);

    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private unsafe delegate int MuxerPushVideoDelegate(
        nint muxer,
        int trackIndex,
        byte* data,
        int size,
        long pts100ns,
        int isKeyframe,
        [Out] byte[] errorBuf,
        int errorBufSize);

    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate int MuxerGetStatsDelegate(nint muxer, out NativeMuxerStats outStats);

    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate int MuxerFinishDelegate(nint muxer, [Out] byte[] errorBuf, int errorBufSize);

    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate void MuxerCloseDelegate(nint muxer);

    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate int RemuxSegmentsDelegate(
        [In] nint[] segmentPathsUtf8,
        int segmentCount,
        nint destinationMp4Utf8,
        double targetDurationSeconds,
        nint commentUtf8,
        [In] nint[]? audioTrackNamesUtf8,
        int audioTrackCount,
        long reserveMoovBytes,
        out NativeRemuxResult outResult,
        [Out] byte[] errorBuf,
        int errorBufSize);

    [LibraryImport("kernel32.dll", SetLastError = true, StringMarshalling = StringMarshalling.Utf16)]
    private static partial nint LoadLibraryExW(string lpLibFileName, nint hFile, uint dwFlags);

    [LibraryImport("kernel32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static partial bool FreeLibrary(nint hLibModule);
}
