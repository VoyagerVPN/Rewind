using System.IO;

namespace Rewind.Preview;

internal static partial class MediaWorker
{
    private static Task<MediaWorkerResponse> HandleProbeCommandAsync(
        MediaWorkerCommand command,
        CancellationToken cancellation) =>
        command.Kind switch
        {
            "probe" => HandleSingleProbeAsync(command, cancellation),
            "find-next" => HandleFindNextAsync(command, cancellation),
            _ => Task.FromResult(new MediaWorkerResponse(
                command.Id,
                false,
                ErrorKind: "invalid-arg",
                Error: $"Unsupported probe command: {command.Kind}")),
        };

    private static async Task<MediaWorkerResponse> HandleSingleProbeAsync(
        MediaWorkerCommand command,
        CancellationToken cancellation)
    {
        if (string.IsNullOrWhiteSpace(command.File))
        {
            return new MediaWorkerResponse(
                command.Id,
                false,
                ErrorKind: "invalid-arg",
                Error: "Probe file path is required.");
        }

        double positionSeconds = command.PositionSeconds ?? 0.0;
        if (!double.IsFinite(positionSeconds))
        {
            return new MediaWorkerResponse(
                command.Id,
                false,
                ErrorKind: "invalid-arg",
                Error: "Probe position must be finite.");
        }

        double windowSeconds = VideoRecovery.DefaultWindowSeconds;
        if (command.WindowSeconds is double requestedWindow)
        {
            if (!double.IsFinite(requestedWindow))
            {
                return new MediaWorkerResponse(
                    command.Id,
                    false,
                    ErrorKind: "invalid-arg",
                    Error: "Probe window must be finite.");
            }
            if (requestedWindow > 0.0)
                windowSeconds = requestedWindow;
        }

        MediaProbeNativeResult result = await VideoRecovery.ProbeInIsolatedWorkerAsync(
            command.File,
            positionSeconds,
            cancellation,
            windowSeconds).ConfigureAwait(false);

        return new MediaWorkerResponse(
            command.Id,
            true,
            DecodedFrames: result.DecodedFrames,
            PositionSeconds: result.FirstFrameSeconds);
    }

    private static async Task<MediaWorkerResponse> HandleFindNextAsync(
        MediaWorkerCommand command,
        CancellationToken cancellation)
    {
        if (string.IsNullOrWhiteSpace(command.File))
        {
            return new MediaWorkerResponse(
                command.Id,
                false,
                ErrorKind: "invalid-arg",
                Error: "Probe file path is required.");
        }

        if (command.DurationSeconds is not double duration || !double.IsFinite(duration))
        {
            return new MediaWorkerResponse(
                command.Id,
                false,
                ErrorKind: "invalid-arg",
                Error: "Probe duration must be finite.");
        }

        double from = command.PositionSeconds ?? 0.0;
        if (!double.IsFinite(from))
        {
            return new MediaWorkerResponse(
                command.Id,
                false,
                ErrorKind: "invalid-arg",
                Error: "Probe position must be finite.");
        }

        double windowSeconds = VideoRecovery.DefaultWindowSeconds;
        if (command.WindowSeconds is double requestedWindow)
        {
            if (!double.IsFinite(requestedWindow))
            {
                return new MediaWorkerResponse(
                    command.Id,
                    false,
                    ErrorKind: "invalid-arg",
                    Error: "Probe window must be finite.");
            }
            if (requestedWindow > 0.0)
                windowSeconds = requestedWindow;
        }

        if (!File.Exists(command.File))
            throw new FileNotFoundException(Localization.Text("Message.TheReplayFileIsUnavailable"), command.File);

        using var deadline = CancellationTokenSource.CreateLinkedTokenSource(cancellation);
        deadline.CancelAfter(VideoRecovery.FindNextTimeout);
        double end = Math.Max(0, duration - .1);
        double step = Math.Max(1, (duration - from) / 16);
        var failedPositions = new List<double>();
        try
        {
            for (int index = 0; index <= 16 && from < end; index++)
            {
                double seconds = Math.Min(end, from + 1 + index * step);
                deadline.Token.ThrowIfCancellationRequested();
                try
                {
                    MediaProbeNativeResult result = await VideoRecovery.ProbeInIsolatedWorkerAsync(
                        command.File,
                        seconds,
                        deadline.Token,
                        windowSeconds).ConfigureAwait(false);
                    return new MediaWorkerResponse(
                        command.Id,
                        true,
                        DecodedFrames: result.DecodedFrames,
                        PositionSeconds: seconds,
                        FailedPositions: failedPositions.Count > 0 ? failedPositions.ToArray() : null);
                }
                catch (InvalidDataException)
                {
                    failedPositions.Add(seconds);
                }
                if (seconds >= end) break;
            }
        }
        catch (OperationCanceledException) when (!cancellation.IsCancellationRequested)
        {
        }

        return new MediaWorkerResponse(
            command.Id,
            true,
            PositionSeconds: null,
            FailedPositions: failedPositions.Count > 0 ? failedPositions.ToArray() : null);
    }
}
