namespace Rewind.Preview;

internal sealed class MediaWorkerAudioState : IAsyncDisposable
{
    public ValueTask DisposeAsync() => ValueTask.CompletedTask;
}

internal static partial class MediaWorker
{
    private static Task<MediaWorkerResponse> HandleAudioCommandAsync(
        MediaWorkerCommand command,
        MediaWorkerAudioState state,
        CancellationToken cancellation)
    {
        _ = state;
        _ = cancellation;
        return Task.FromResult(new MediaWorkerResponse(
            command.Id,
            false,
            ErrorKind: "not-supported",
            Error: "Media worker audio handler is not implemented yet."));
    }
}
