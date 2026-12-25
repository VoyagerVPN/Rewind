using System.IO;

namespace Rewind.Preview;

internal static partial class MediaWorker
{
    private static Task<MediaWorkerResponse> HandleInspectCommandAsync(
        MediaWorkerCommand command,
        CancellationToken cancellation)
    {
        cancellation.ThrowIfCancellationRequested();
        if (string.IsNullOrWhiteSpace(command.File))
        {
            return Task.FromResult(new MediaWorkerResponse(
                command.Id,
                false,
                ErrorKind: "invalid-arg",
                Error: "Clip file path is required."));
        }
        if (command.MaxThumbnailWidth is <= 0)
        {
            return Task.FromResult(new MediaWorkerResponse(
                command.Id,
                false,
                ErrorKind: "invalid-arg",
                Error: "MaxThumbnailWidth must be positive."));
        }
        if (!File.Exists(command.File))
            throw new FileNotFoundException(Localization.Text("Message.TheReplayFileIsUnavailable"), command.File);

        int maxThumbnailWidth = command.MaxThumbnailWidth ?? 480;
        MediaClipNativeInfo info;
        try
        {
            info = MediaCoreNative.Current.InspectClip(
                command.File,
                command.ThumbnailPath,
                maxThumbnailWidth);
        }
        catch (IOException error) when (error is not FileNotFoundException && !File.Exists(command.File))
        {
            throw new FileNotFoundException(Localization.Text("Message.TheReplayFileIsUnavailable"), command.File, error);
        }

        return Task.FromResult(new MediaWorkerResponse(
            command.Id,
            true,
            Width: info.Width,
            Height: info.Height,
            Fps: info.Fps,
            DurationSeconds: info.DurationSeconds,
            AudioStreamCount: info.AudioStreamCount,
            ThumbnailWritten: info.ThumbnailWritten));
    }
}
