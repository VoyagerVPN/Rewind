using System.IO;
using System.Text.Json;

namespace Rewind.Preview;

internal static class VideoRecovery
{
    internal const double DefaultWindowSeconds = 0.5;
    internal static readonly TimeSpan ProbeTimeout = TimeSpan.FromSeconds(5);
    internal static readonly TimeSpan FindNextTimeout = TimeSpan.FromSeconds(25);

    public static async Task<double?> FindNextAsync(string file, double from, double duration, IProgress<double> progress, Action<double> failedProbe, CancellationToken cancellation)
    {
        if (!File.Exists(file)) throw new FileNotFoundException(Localization.Text("Message.TheReplayFileIsUnavailable"), file);
        using var deadline = CancellationTokenSource.CreateLinkedTokenSource(cancellation);
        deadline.CancelAfter(FindNextTimeout);
        double end = Math.Max(0, duration - .1), step = Math.Max(1, (duration - from) / 16);
        try
        {
            for (int index = 0; index <= 16 && from < end; index++)
            {
                double seconds = Math.Min(end, from + 1 + index * step);
                deadline.Token.ThrowIfCancellationRequested(); progress.Report(seconds);
                try { await ProbeAsync(file, seconds, deadline.Token); return seconds; }
                catch (InvalidDataException) { failedProbe(seconds); }
                if (seconds >= end) break;
            }
        }
        catch (OperationCanceledException) when (!cancellation.IsCancellationRequested) { }
        return null;
    }

    // Делегирует проверку в изолированный --media-worker, чтобы не загружать libav* в основной процесс записи.
    public static async Task ProbeAsync(string file, double seconds, CancellationToken cancellation)
    {
        if (string.IsNullOrWhiteSpace(file) || !File.Exists(file))
            throw new FileNotFoundException(Localization.Text("Message.TheReplayFileIsUnavailable"), file);

        MediaWorkerResponse response;
        try
        {
            response = await MediaWorkerProcess.Shared.ExecuteAsync(
                id => new MediaWorkerCommand(
                    id,
                    "probe",
                    File: file,
                    PositionSeconds: seconds,
                    WindowSeconds: DefaultWindowSeconds),
                ProbeTimeout,
                cancellation).ConfigureAwait(false);
        }
        catch (TimeoutException error)
        {
            throw new TimeoutException(Localization.Text("Message.TheSegmentCheckTimedOutTryAgainOrChooseALaterPosition"), error);
        }
        catch (OperationCanceledException error) when (!cancellation.IsCancellationRequested)
        {
            throw new TimeoutException(Localization.Text("Message.TheSegmentCheckTimedOutTryAgainOrChooseALaterPosition"), error);
        }
        catch (Exception error) when (error is InvalidDataException or IOException or JsonException or ObjectDisposedException)
        {
            if (!File.Exists(file))
                throw new FileNotFoundException(Localization.Text("Message.TheReplayFileIsUnavailable"), file, error);
            throw new InvalidDataException(Localization.Text("Message.CouldNotPlayThisSegmentTryALaterPositionOrFindAnAvailableSegment"), error);
        }

        if (!response.Ok)
        {
            Exception workerError = MediaWorkerProcess.ToException(response);
            throw response.ErrorKind switch
            {
                "not-found" => new FileNotFoundException(Localization.Text("Message.TheReplayFileIsUnavailable"), file, workerError),
                "timeout" => new TimeoutException(Localization.Text("Message.TheSegmentCheckTimedOutTryAgainOrChooseALaterPosition"), workerError),
                "cancelled" when cancellation.IsCancellationRequested => new OperationCanceledException(cancellation),
                "invalid-data" => new InvalidDataException(Localization.Text("Message.CouldNotPlayThisSegmentTryALaterPositionOrFindAnAvailableSegment"), workerError),
                _ => workerError,
            };
        }

        if ((response.DecodedFrames ?? 0) <= 0)
        {
            throw new InvalidDataException(
                Localization.Text("Message.CouldNotPlayThisSegmentTryALaterPositionOrFindAnAvailableSegment"),
                new InvalidDataException(Localization.Text("Message.ThisSegmentHasNoReadableFrames")));
        }
    }

    // Вызывается только из уже изолированных дочерних процессов (--video-worker / --media-worker).
    internal static async Task<MediaProbeNativeResult> ProbeInIsolatedWorkerAsync(
        string file,
        double seconds,
        CancellationToken cancellation,
        double windowSeconds = DefaultWindowSeconds)
    {
        if (string.IsNullOrWhiteSpace(file) || !File.Exists(file))
            throw new FileNotFoundException(Localization.Text("Message.TheReplayFileIsUnavailable"), file);

        using var timeout = CancellationTokenSource.CreateLinkedTokenSource(cancellation);
        timeout.CancelAfter(ProbeTimeout);
        // Проверяем выбранный участок, а не начало файла: ошибки до точки перехода допустимы.
        Task<MediaProbeNativeResult> probeTask = Task.Run(() => MediaCoreNative.Current.ProbeVideo(file, seconds, windowSeconds));
        _ = probeTask.ContinueWith(
            static task => _ = task.Exception,
            CancellationToken.None,
            TaskContinuationOptions.OnlyOnFaulted | TaskContinuationOptions.ExecuteSynchronously,
            TaskScheduler.Default);

        try
        {
            MediaProbeNativeResult result = await probeTask.WaitAsync(timeout.Token).ConfigureAwait(false);
            if (result.DecodedFrames < 1)
                throw new InvalidDataException(Localization.Text("Message.ThisSegmentHasNoReadableFrames"));
            return result;
        }
        catch (FileNotFoundException error)
        {
            throw new InvalidOperationException(error.Message, error);
        }
        catch (IOException error)
        {
            if (!File.Exists(file))
                throw new FileNotFoundException(Localization.Text("Message.TheReplayFileIsUnavailable"), file, error);
            throw new InvalidDataException(Localization.Text("Message.CouldNotPlayThisSegmentTryALaterPositionOrFindAnAvailableSegment"), error);
        }
        catch (InvalidDataException error)
        {
            throw new InvalidDataException(Localization.Text("Message.CouldNotPlayThisSegmentTryALaterPositionOrFindAnAvailableSegment"), error);
        }
        catch (OperationCanceledException error) when (!cancellation.IsCancellationRequested)
        {
            throw new TimeoutException(Localization.Text("Message.TheSegmentCheckTimedOutTryAgainOrChooseALaterPosition"), error);
        }
    }
}
