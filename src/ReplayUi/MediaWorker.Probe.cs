namespace Rewind.Preview;

internal static partial class MediaWorker
{
    private static Task<MediaWorkerResponse> HandleProbeCommandAsync(
        MediaWorkerCommand command,
        CancellationToken cancellation)
    {
        _ = cancellation;
        return Task.FromResult(new MediaWorkerResponse(
            command.Id,
            false,
            ErrorKind: "not-supported",
            Error: "Media worker probe handler is not implemented yet."));
    }
}
