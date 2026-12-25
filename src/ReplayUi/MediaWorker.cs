using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.IO.Pipes;
using System.Runtime.InteropServices;
using System.Text.Json;
using System.Text.Json.Serialization;

namespace Rewind.Preview;

internal sealed record MediaWorkerCommand(
    long Id,
    string Kind,
    [property: JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] string? File = null,
    [property: JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] string? ThumbnailPath = null,
    [property: JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] double? PositionSeconds = null,
    [property: JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] double? DurationSeconds = null,
    [property: JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] double? WindowSeconds = null,
    [property: JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] int? MaxThumbnailWidth = null,
    [property: JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] string? PcmPipeName = null,
    [property: JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] MediaAudioSlotDto[]? AudioSlots = null);

internal sealed record MediaAudioSlotDto(string? File, int StreamOrdinal);

internal sealed record MediaWorkerResponse(
    long Id,
    bool Ok,
    [property: JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] string? ErrorKind = null,
    [property: JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] string? Error = null,
    [property: JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] int? AbiVersion = null,
    [property: JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] int? DecodedFrames = null,
    [property: JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] double? PositionSeconds = null,
    [property: JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] int? Width = null,
    [property: JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] int? Height = null,
    [property: JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] double? Fps = null,
    [property: JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] double? DurationSeconds = null,
    [property: JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] int? AudioStreamCount = null,
    [property: JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] bool? ThumbnailWritten = null,
    [property: JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)] double[]? FailedPositions = null);

// Долгоживущий изолированный worker-процесс для операций libav* над пользовательскими файлами:
// сбой или повреждение битого клипа завершает только worker без влияния на процесс записи.
internal static partial class MediaWorker
{
    public static async Task RunAsync(string pipeName, int parentId)
    {
        // SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX
        _ = SetErrorMode(0x8003);
        _ = ExitWithParentAsync(parentId);
        using var pipe = new NamedPipeClientStream(".", pipeName, PipeDirection.InOut, PipeOptions.Asynchronous);
        await pipe.ConnectAsync(10000).ConfigureAwait(false);
        using var reader = new StreamReader(pipe, leaveOpen: true);
        using var writer = new StreamWriter(pipe, leaveOpen: true) { AutoFlush = true };
        using var cancellation = new CancellationTokenSource();
        var audioSession = new MediaWorkerAudioState();
        try
        {
            while (await reader.ReadLineAsync(cancellation.Token).ConfigureAwait(false) is string line)
            {
                MediaWorkerCommand command = JsonSerializer.Deserialize<MediaWorkerCommand>(line)
                    ?? throw new IOException("Empty media worker command.");
                if (command.Kind == "close")
                {
                    await writer.WriteLineAsync(JsonSerializer.Serialize(new MediaWorkerResponse(command.Id, true))).ConfigureAwait(false);
                    return;
                }
                MediaWorkerResponse response = await DispatchAsync(command, audioSession, cancellation.Token).ConfigureAwait(false);
                await writer.WriteLineAsync(JsonSerializer.Serialize(response)).ConfigureAwait(false);
            }
        }
        finally
        {
            cancellation.Cancel();
            await audioSession.DisposeAsync().ConfigureAwait(false);
        }
    }

    private static async Task<MediaWorkerResponse> DispatchAsync(MediaWorkerCommand command, MediaWorkerAudioState audioState, CancellationToken cancellation)
    {
        try
        {
            return command.Kind switch
            {
                "ping" => new MediaWorkerResponse(command.Id, true, AbiVersion: MediaCoreNative.Current.GetVersion()),
                "probe" or "find-next" => await HandleProbeCommandAsync(command, cancellation).ConfigureAwait(false),
                "inspect" => await HandleInspectCommandAsync(command, cancellation).ConfigureAwait(false),
                "audio-open" or "audio-seek" or "audio-stop" => await HandleAudioCommandAsync(command, audioState, cancellation).ConfigureAwait(false),
                _ => new MediaWorkerResponse(command.Id, false, ErrorKind: "invalid-arg", Error: $"Unknown media worker command: {command.Kind}"),
            };
        }
        catch (FileNotFoundException error)
        {
            return new MediaWorkerResponse(command.Id, false, ErrorKind: "not-found", Error: error.Message);
        }
        catch (ArgumentException error)
        {
            return new MediaWorkerResponse(command.Id, false, ErrorKind: "invalid-arg", Error: error.Message);
        }
        catch (InvalidDataException error)
        {
            return new MediaWorkerResponse(command.Id, false, ErrorKind: "invalid-data", Error: error.Message);
        }
        catch (NotSupportedException error)
        {
            return new MediaWorkerResponse(command.Id, false, ErrorKind: "not-supported", Error: error.Message);
        }
        catch (TimeoutException error)
        {
            return new MediaWorkerResponse(command.Id, false, ErrorKind: "timeout", Error: error.Message);
        }
        catch (OperationCanceledException) when (cancellation.IsCancellationRequested)
        {
            return new MediaWorkerResponse(command.Id, false, ErrorKind: "cancelled", Error: "Media worker cancelled.");
        }
        catch (Exception error)
        {
            return new MediaWorkerResponse(command.Id, false, ErrorKind: "error", Error: error.Message);
        }
    }

    private static async Task ExitWithParentAsync(int id)
    {
        try
        {
            using Process parent = Process.GetProcessById(id);
            await parent.WaitForExitAsync().ConfigureAwait(false);
        }
        catch (Exception error) when (error is ArgumentException or InvalidOperationException or Win32Exception)
        {
        }
        var watchdog = new Thread(() =>
        {
            Thread.Sleep(1500);
            TerminateProcess(GetCurrentProcess(), 0);
        })
        { IsBackground = true, Name = "Rewind media worker exit watchdog" };
        watchdog.Start();
        Environment.Exit(0);
    }

    [LibraryImport("kernel32.dll")]
    private static partial uint SetErrorMode(uint mode);

    [LibraryImport("kernel32.dll")]
    private static partial nint GetCurrentProcess();

    [LibraryImport("kernel32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static partial bool TerminateProcess(nint process, uint exitCode);
}
