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

internal readonly record struct MediaProbeNativeResult(int DecodedFrames, double FirstFrameSeconds);

internal readonly record struct MediaClipNativeInfo(int Width, int Height, double Fps, double DurationSeconds, int AudioStreamCount, bool ThumbnailWritten);

// Нативная обёртка Rewind.MediaCore.dll (LGPL-3.0 libav*). Вызывается только из изолированных worker-процессов
// для ненадёжных пользовательских файлов, чтобы сбой декодера не влиял на фоновую запись.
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

            int abi = _version();
            if (abi != 1)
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

    [LibraryImport("kernel32.dll", SetLastError = true, StringMarshalling = StringMarshalling.Utf16)]
    private static partial nint LoadLibraryExW(string lpLibFileName, nint hFile, uint dwFlags);

    [LibraryImport("kernel32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static partial bool FreeLibrary(nint hLibModule);
}
