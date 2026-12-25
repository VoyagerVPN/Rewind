using Rewind.DiskBuffer;

namespace Rewind.Preview;

internal sealed record ReplayExportRequest(string Comment, string[] AudioSources, int Fps, double Seconds);
internal sealed record ReplayExportDiagnostics(double Milliseconds, long InputBytes, bool HeaderReserved, RemuxNativeResult Result);

internal static class ReplayExport
{
    public const string Extension = "mp4";
    private const long OneMiB = 1024L * 1024;

    internal static long ReserveMoovBytes(double seconds, int fps, int audioTrackCount)
    {
        long estimate = OneMiB + (long)Math.Ceiling((seconds + 1) * (fps + audioTrackCount * 47) * 24);
        return (estimate + OneMiB - 1) / OneMiB * OneMiB;
    }

    public static async Task<ReplayExportDiagnostics> ExportAsync(IReadOnlyList<MediaSegment> segments, string destination,
        ReplayExportRequest request, CancellationToken cancellation = default)
    {
        if (segments.Count == 0 || !double.IsFinite(request.Seconds) || request.Seconds <= 0)
            throw new ArgumentException(Localization.Text("Message.ExportRequiresCompletedSegmentsAndAPositiveDuration"));
        cancellation.ThrowIfCancellationRequested();
        var timer = System.Diagnostics.Stopwatch.StartNew();
        long reserve = ReserveMoovBytes(request.Seconds, request.Fps, request.AudioSources.Length);
        string[] files = segments.Select(segment => segment.Path).ToArray();
        RemuxNativeResult result = await Task.Run(
            () => MediaCoreNative.Current.RemuxSegments(
                files,
                destination,
                request.Seconds,
                request.Comment,
                request.AudioSources,
                reserve),
            cancellation).ConfigureAwait(false);
        return new ReplayExportDiagnostics(timer.Elapsed.TotalMilliseconds, result.InputBytes, result.HeaderReserved, result);
    }
}
