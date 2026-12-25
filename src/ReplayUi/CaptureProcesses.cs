using System.Buffers;
using System.ComponentModel;
using System.Diagnostics;
using System.Text;

namespace Rewind.Preview;

internal static class CaptureProcesses
{
    private const int InputBufferSize = 256 * 1024;
    private static readonly object ToolsLock = new();
    private static FfmpegTools? _tools;
    private static FfmpegTools Tools
    {
        get
        {
            lock (ToolsLock)
                return _tools ??= FfmpegTools.Find(AppContext.BaseDirectory)
                    ?? throw new InvalidOperationException(Localization.Format("Message.FfmpegVersionRequired", FfmpegTools.MinimumVersion));
        }
    }
    public static string Ffmpeg => Tools.Ffmpeg;
    public static string Ffprobe => Tools.Ffprobe;

    public static Process Start(string executable, IEnumerable<string> arguments)
    {
        var info = new ProcessStartInfo(executable)
        {
            UseShellExecute = false, CreateNoWindow = true,
            RedirectStandardOutput = true, RedirectStandardError = true, RedirectStandardInput = true
        };
        foreach (string argument in arguments) info.ArgumentList.Add(argument);
        Process process = Process.Start(info) ?? throw new InvalidOperationException(Localization.Text("Message.CouldNotStartFfmpeg"));
        ProcessJobObject.Attach(process);
        return process;
    }

    public static void TryKill(Process? process)
    {
        if (process is null) return;
        try
        {
            if (!process.HasExited) process.Kill(entireProcessTree: true);
        }
        catch (Exception error) when (error is Win32Exception or InvalidOperationException or ObjectDisposedException)
        {
        }
    }

    public static async Task<string> RunAsync(string executable, IEnumerable<string> arguments, TimeSpan timeout, Action<string>? nonFatalDiagnostics = null,
        IReadOnlyList<string>? inputFiles = null, CancellationToken cancellation = default)
    {
        using Process process = Start(executable, arguments);
        Task<string> output = ReadBoundedAsync(process.StandardOutput, 2 * 1024 * 1024);
        Task<string> error = ReadBoundedAsync(process.StandardError, 16000);
        using var deadline = CancellationTokenSource.CreateLinkedTokenSource(cancellation);
        deadline.CancelAfter(timeout);
        Task input = inputFiles is null ? Task.CompletedTask : WriteInputFilesAsync(process, inputFiles, deadline);
        try { await Task.WhenAll(process.WaitForExitAsync(deadline.Token), input); }
        catch
        {
            TryKill(process);
            try { await process.WaitForExitAsync(CancellationToken.None); }
            catch (Exception exitError) when (exitError is Win32Exception or InvalidOperationException or ObjectDisposedException) { }
            try { await Task.WhenAll(output, error); }
            catch (Exception) { }
            throw;
        }
        string stderr = await error;
        string stdout = await output;
        if (process.ExitCode != 0)
            throw new InvalidOperationException($"{System.IO.Path.GetFileName(executable)} ({process.ExitCode}): {stderr}");
        if (!string.IsNullOrWhiteSpace(stderr)) nonFatalDiagnostics?.Invoke(stderr);
        return stdout;
    }

    private static async Task WriteInputFilesAsync(Process process, IReadOnlyList<string> files, CancellationTokenSource deadline)
    {
        byte[] block = ArrayPool<byte>.Shared.Rent(InputBufferSize);
        try
        {
            foreach (string file in files)
            {
                await using var source = new System.IO.FileStream(file, System.IO.FileMode.Open, System.IO.FileAccess.Read,
                    System.IO.FileShare.Read | System.IO.FileShare.Delete, InputBufferSize, System.IO.FileOptions.Asynchronous | System.IO.FileOptions.SequentialScan);
                int count;
                while ((count = await source.ReadAsync(block.AsMemory(0, InputBufferSize), deadline.Token)) > 0)
                {
                    try { await process.StandardInput.BaseStream.WriteAsync(block.AsMemory(0, count), deadline.Token); }
                    catch (System.IO.IOException)
                    {
                        // Ограничение -t может закончить экспорт раньше хвоста последнего зарезервированного файла.
                        await process.WaitForExitAsync(deadline.Token);
                        // При отказе процесса RunAsync вернёт код выхода и stderr вместо ошибки закрытого stdin.
                        return;
                    }
                }
            }
        }
        catch
        {
            try { deadline.Cancel(); } catch (ObjectDisposedException) { }
            throw;
        }
        finally
        {
            ArrayPool<byte>.Shared.Return(block);
            try { process.StandardInput.Close(); }
            catch (Exception error) when (error is System.IO.IOException or ObjectDisposedException or InvalidOperationException) { }
        }
    }

    private static async Task<string> ReadBoundedAsync(System.IO.StreamReader reader, int capacity)
    {
        var text = new StringBuilder();
        char[] block = new char[4096];
        int count;
        while ((count = await reader.ReadAsync(block)) > 0)
        {
            text.Append(block, 0, count);
            if (text.Length > capacity) text.Remove(0, text.Length - capacity);
        }
        return text.ToString();
    }
}
