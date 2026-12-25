using System.Collections.Concurrent;
using System.Globalization;
using System.IO;
using System.Security.Cryptography;
using System.Text;
using System.Text.Json;

namespace Rewind.Preview;

internal sealed record LibraryEntry(Clip Clip, string Game, string Folder, DateTime CreatedUtc, long Bytes, DateTime? ModifiedUtc = null);
internal sealed record LibraryPreferences(string[] Folders, bool ListView = false, double Zoom = .65, int Sort = 0, int RecentSort = 0, int RecentGrouping = 0);

internal sealed partial class ReplayLibraryIndex(string cache, UiTelemetry telemetry)
{
    private readonly SemaphoreSlim _probeGate = new(1);
    private readonly SemaphoreSlim _playbackProbeGate = new(1);
    private readonly ConcurrentDictionary<string, Task<Clip>> _activeProbes = new(StringComparer.OrdinalIgnoreCase);
    private readonly ConcurrentDictionary<string, (long Bytes, DateTime ModifiedUtc, DateTime FailedUtc)> _failedProbes = new(StringComparer.OrdinalIgnoreCase);
    private static readonly TimeSpan NegativeProbeTtl = TimeSpan.FromMinutes(5);
    private static readonly HashSet<string> Extensions = new(StringComparer.OrdinalIgnoreCase) { ".mp4", ".mkv", ".mov", ".webm" };
    private static readonly HashSet<string> Ignored = new(StringComparer.OrdinalIgnoreCase) { "Buffer", "Rewind-QA", "$RECYCLE.BIN", "System Volume Information" };

    private static Clip Unprobed(string file) => new(Path.GetFileNameWithoutExtension(file), "", file, "", [null, null, null], 0, 30);

    internal static string CacheKey(string fullPath, long bytes, DateTime modifiedUtc) =>
        Convert.ToHexString(SHA256.HashData(Encoding.UTF8.GetBytes(
            string.Create(CultureInfo.InvariantCulture, $"{fullPath}\n{bytes}\n{modifiedUtc.Ticks}"))));

    internal static bool IsSha256Hex(string value)
    {
        if (value.Length != 64) return false;
        foreach (char c in value)
            if (!Uri.IsHexDigit(c)) return false;
        return true;
    }

    internal static void TryDeleteClipCache(string cacheDirectory, string file, long bytes, DateTime modifiedUtc)
    {
        string fullPath = Path.GetFullPath(file);
        string key = CacheKey(fullPath, bytes, modifiedUtc);
        TryDeleteFile(Path.Combine(cacheDirectory, key + ".json"));
        TryDeleteFile(Path.Combine(cacheDirectory, key + ".jpg"));
    }

    private static void TryDeleteFile(string path)
    {
        try { if (File.Exists(path)) File.Delete(path); }
        catch (Exception error) when (error is IOException or UnauthorizedAccessException) { }
    }

    private static bool HasThumbnail(string path)
    {
        if (string.IsNullOrWhiteSpace(path)) return false;
        try { var file = new FileInfo(path); return file.Exists && file.Length > 0; }
        catch (Exception error) when (error is IOException or UnauthorizedAccessException or ArgumentException) { return false; }
    }

    public async Task<Clip> PreparePlaybackAsync(Clip clip, CancellationToken cancellation)
    {
        if (clip.Screens is not { Length: > 1 } screens) return await PreparePlaybackScreenAsync(clip, cancellation);
        Clip primary = await PreparePlaybackScreenAsync(clip with { Screens = null }, cancellation);
        Clip[] updatedScreens = screens
            .Select(screen => string.Equals(screen.Video, primary.Video, StringComparison.OrdinalIgnoreCase) ? primary : screen)
            .ToArray();
        Clip[] siblings = updatedScreens
            .Where(screen => !string.Equals(screen.Video, primary.Video, StringComparison.OrdinalIgnoreCase))
            .ToArray();
        if (siblings.Length > 0)
        {
            _ = Task.Run(async () =>
            {
                foreach (Clip sibling in siblings)
                {
                    if (_disposed) return;
                    try { await PreparePlaybackScreenAsync(sibling, CancellationToken.None).ConfigureAwait(false); }
                    catch (Exception error) when (error is IOException or InvalidOperationException or InvalidDataException or UnauthorizedAccessException or OperationCanceledException or JsonException) { }
                }
            }, CancellationToken.None);
        }
        return primary with { Screens = updatedScreens };
    }

    private Task<Clip> PreparePlaybackScreenAsync(Clip clip, CancellationToken cancellation)
    {
        cancellation.ThrowIfCancellationRequested();
        // Плееру не нужен JPEG: готовая метадата не должна ждать очередь фоновых превью.
        if (double.IsFinite(clip.Duration) && clip.Duration > 0 && double.IsFinite(clip.Fps) && clip.Fps > 0)
            return Task.FromResult(clip);
        return PrepareCoreAsync(clip, preview: false, cancellation);
    }

    public Task<Clip> PrepareAsync(Clip clip, CancellationToken cancellation) => PrepareCoreAsync(clip, preview: true, cancellation);

    private async Task<Clip> PrepareCoreAsync(Clip clip, bool preview, CancellationToken cancellation)
    {
        cancellation.ThrowIfCancellationRequested();
        if (double.IsFinite(clip.Duration) && clip.Duration > 0 && double.IsFinite(clip.Fps) && clip.Fps > 0 && (!preview || HasThumbnail(clip.Thumbnail)))
            return clip;
        string fullPath = Path.GetFullPath(clip.Video);
        string probeKey = (preview ? "preview|" : "playback|") + fullPath;
        var pending = new TaskCompletionSource<Clip>(TaskCreationOptions.RunContinuationsAsynchronously);
        Task<Clip> active = _activeProbes.GetOrAdd(probeKey, pending.Task);
        if (ReferenceEquals(active, pending.Task))
            _ = RunSharedProbeAsync(probeKey, clip, preview, pending);
        return await active.WaitAsync(cancellation).ConfigureAwait(false);
    }

    private async Task RunSharedProbeAsync(string probeKey, Clip clip, bool preview, TaskCompletionSource<Clip> completion)
    {
        try
        {
            Clip result = await ProbeClipCoreAsync(clip, preview).ConfigureAwait(false);
            completion.TrySetResult(result);
        }
        catch (Exception error) { completion.TrySetException(error); }
        finally { _activeProbes.TryRemove(new KeyValuePair<string, Task<Clip>>(probeKey, completion.Task)); }
    }

    private async Task<Clip> ProbeClipCoreAsync(Clip clip, bool preview)
    {
        if (clip.Duration == 0 && clip.EventId is null)
        {
            SavedReplay? saved = await Task.Run(() => ReplayMetadata.Read(clip.Video)).ConfigureAwait(false);
            if (saved is not null) clip = OverlayWindow.ClipFromReplay(saved, false);
        }
        if (double.IsFinite(clip.Duration) && clip.Duration > 0 && double.IsFinite(clip.Fps) && clip.Fps > 0 && (!preview || HasThumbnail(clip.Thumbnail)))
            return clip;
        // Два ограниченных потока: открытие файла не ждёт фоновой генерации JPEG.
        SemaphoreSlim gate = preview ? _probeGate : _playbackProbeGate;
        await gate.WaitAsync().ConfigureAwait(false);
        try
        {
            var info = new FileInfo(clip.Video);
            if (!info.Exists) throw new FileNotFoundException(Localization.Text("Message.TheReplayFileIsUnavailable"), info.FullName);
            if (_failedProbes.TryGetValue(info.FullName, out var failed) &&
                failed.Bytes == info.Length &&
                failed.ModifiedUtc == info.LastWriteTimeUtc &&
                DateTime.UtcNow - failed.FailedUtc < NegativeProbeTtl)
                throw new InvalidDataException("Cached negative probe result for unreadable media file.");

            string key = CacheKey(info.FullName, info.Length, info.LastWriteTimeUtc);
            try { Directory.CreateDirectory(cache); }
            catch (Exception error) when (error is IOException or UnauthorizedAccessException)
            { telemetry.Event("library-cache-unavailable", new { error.Message }); }
            string metadata = Path.Combine(cache, key + ".json"), thumbnail = Path.Combine(cache, key + ".jpg");
            if (File.Exists(metadata))
            {
                Clip? cached = null;
                try { cached = JsonSerializer.Deserialize<Clip>(await File.ReadAllTextAsync(metadata).ConfigureAwait(false)); }
                catch (Exception error) when (error is IOException or UnauthorizedAccessException or JsonException)
                { telemetry.Event("library-cache-unavailable", new { file = Path.GetFileName(metadata), error.Message }); }
                if (cached is not null && double.IsFinite(cached.Duration) && cached.Duration > 0 && double.IsFinite(cached.Fps) && cached.Fps > 0 && (!preview || HasThumbnail(thumbnail)))
                {
                    Clip restored = clip with
                    {
                        Duration = cached.Duration,
                        Fps = cached.Fps,
                        Thumbnail = preview && HasThumbnail(thumbnail) ? thumbnail : clip.Thumbnail,
                        EmbeddedSystemAudio = cached.EmbeddedSystemAudio,
                        EmbeddedAudioSources = cached.EmbeddedAudioSources
                    };
                    StorePrepared(restored);
                    return restored;
                }
            }

            double fps, duration;
            int audioCount;
            try
            {
                string output = await CaptureProcesses.RunAsync(CaptureProcesses.Ffprobe,
                    ["-v", "error", "-show_streams", "-show_format", "-of", "json", clip.Video], TimeSpan.FromSeconds(15),
                    warning => telemetry.Event("library-source-diagnostics", new { clip.Video, warning }),
                    cancellation: CancellationToken.None).ConfigureAwait(false);
                using JsonDocument document = JsonDocument.Parse(output);
                if (!document.RootElement.TryGetProperty("streams", out JsonElement streamsElement) || streamsElement.ValueKind != JsonValueKind.Array)
                    throw new InvalidDataException("Media file has no streams.");
                JsonElement[] streams = streamsElement.EnumerateArray().ToArray();
                JsonElement video = streams.FirstOrDefault(stream =>
                    stream.TryGetProperty("codec_type", out JsonElement codecType) && codecType.GetString() == "video");
                if (video.ValueKind == JsonValueKind.Undefined)
                    throw new InvalidDataException("Media file has no video stream.");
                if (clip.EventId is not null && double.IsFinite(clip.Fps) && clip.Fps > 0)
                    fps = clip.Fps;
                else if (!TryParseFrameRate(video, "avg_frame_rate", out fps) && !TryParseFrameRate(video, "r_frame_rate", out fps))
                    fps = 30.0;
                if (!TryParseDuration(document.RootElement, video, out duration))
                    throw new InvalidDataException("Media file duration is unavailable.");
                audioCount = streams.Count(stream =>
                    stream.TryGetProperty("codec_type", out JsonElement codecType) && codecType.GetString() == "audio");
            }
            catch (Exception error) when (error is InvalidOperationException or InvalidDataException or JsonException or FormatException)
            {
                if (_failedProbes.Count >= 512) _failedProbes.Clear();
                _failedProbes[info.FullName] = (info.Length, info.LastWriteTimeUtc, DateTime.UtcNow);
                throw;
            }
            _failedProbes.TryRemove(info.FullName, out _);

            string[]? sources = clip.EmbeddedAudioSources ?? (audioCount == 2 ? ["system", "microphone"] : audioCount == 3 ? ["system", "discord", "microphone"] : null);
            string preparedThumbnail = preview && HasThumbnail(thumbnail) ? thumbnail : clip.Thumbnail;
            if (preview && !HasThumbnail(thumbnail))
            {
                string tempThumbnail = Path.Combine(cache, $"{key}.{Guid.NewGuid():N}.tmp.jpg");
                try
                {
                    await CaptureProcesses.RunAsync(CaptureProcesses.Ffmpeg,
                        ["-hide_banner", "-v", "error", "-nostdin", "-y", "-ss", "0", "-i", clip.Video, "-threads", "1", "-frames:v", "1", "-vf", "scale=480:-2", "-f", "mjpeg", tempThumbnail],
                        TimeSpan.FromSeconds(20),
                        warning => telemetry.Event("library-source-diagnostics", new { clip.Video, warning }),
                        cancellation: CancellationToken.None).ConfigureAwait(false);
                    if (HasThumbnail(tempThumbnail))
                    {
                        File.Move(tempThumbnail, thumbnail, overwrite: true);
                        preparedThumbnail = thumbnail;
                    }
                }
                catch (Exception error) when (error is InvalidOperationException or InvalidDataException or OperationCanceledException or IOException or UnauthorizedAccessException)
                { telemetry.Event("library-thumbnail-unavailable", new { clip.Video, error.Message }); }
                finally { TryDeleteFile(tempThumbnail); }
            }

            Clip ready = clip with
            {
                Duration = duration,
                Fps = fps,
                Thumbnail = preparedThumbnail,
                EmbeddedAudioSources = sources,
                EmbeddedSystemAudio = sources is null && audioCount > 0
            };
            string tempMetadata = metadata + "." + Guid.NewGuid().ToString("N") + ".tmp";
            try
            {
                await File.WriteAllTextAsync(tempMetadata, JsonSerializer.Serialize(ready)).ConfigureAwait(false);
                File.Move(tempMetadata, metadata, overwrite: true);
            }
            catch (Exception error) when (error is IOException or UnauthorizedAccessException)
            { telemetry.Event("library-cache-save-error", new { file = Path.GetFileName(metadata), error.Message }); }
            finally { TryDeleteFile(tempMetadata); }

            StorePrepared(ready);
            return ready;
        }
        finally { gate.Release(); }
    }

    private static bool TryParseFrameRate(JsonElement video, string property, out double fps)
    {
        fps = 0;
        if (!video.TryGetProperty(property, out JsonElement element) || element.ValueKind != JsonValueKind.String) return false;
        string? raw = element.GetString();
        if (string.IsNullOrWhiteSpace(raw)) return false;
        string[] parts = raw.Split('/');
        if (!double.TryParse(parts[0], NumberStyles.Float, CultureInfo.InvariantCulture, out double numerator)) return false;
        double denominator = 1;
        if (parts.Length > 1 && (!double.TryParse(parts[1], NumberStyles.Float, CultureInfo.InvariantCulture, out denominator) || denominator <= 0))
            return false;
        double candidate = numerator / denominator;
        if (!double.IsFinite(candidate) || candidate <= 0 || candidate > 1000) return false;
        fps = candidate;
        return true;
    }

    private static bool TryParseDuration(JsonElement root, JsonElement video, out double duration)
    {
        duration = 0;
        if (root.TryGetProperty("format", out JsonElement format) && TryReadPositiveSeconds(format, "duration", out duration))
            return true;
        if (TryReadPositiveSeconds(video, "duration", out duration))
            return true;
        if (TryReadTagDuration(video, out duration))
            return true;
        if (root.TryGetProperty("format", out JsonElement formatForTags) && TryReadTagDuration(formatForTags, out duration))
            return true;
        return false;
    }

    private static bool TryReadPositiveSeconds(JsonElement container, string property, out double seconds)
    {
        seconds = 0;
        if (!container.TryGetProperty(property, out JsonElement element)) return false;
        if (element.ValueKind == JsonValueKind.Number && element.TryGetDouble(out double numeric) && double.IsFinite(numeric) && numeric > 0)
        {
            seconds = numeric;
            return true;
        }
        if (element.ValueKind == JsonValueKind.String &&
            double.TryParse(element.GetString(), NumberStyles.Float, CultureInfo.InvariantCulture, out double parsed) &&
            double.IsFinite(parsed) && parsed > 0)
        {
            seconds = parsed;
            return true;
        }
        return false;
    }

    private static bool TryReadTagDuration(JsonElement container, out double seconds)
    {
        seconds = 0;
        if (!container.TryGetProperty("tags", out JsonElement tags) || tags.ValueKind != JsonValueKind.Object) return false;
        foreach (JsonProperty property in tags.EnumerateObject())
        {
            if (!property.Name.StartsWith("DURATION", StringComparison.OrdinalIgnoreCase) || property.Value.ValueKind != JsonValueKind.String)
                continue;
            string? raw = property.Value.GetString();
            if (string.IsNullOrWhiteSpace(raw)) continue;
            // Формат MKV/WebM: "00:01:23.456000000" — TimeSpan принимает до 7 знаков после точки.
            int dot = raw.IndexOf('.');
            if (dot >= 0 && raw.Length - dot - 1 > 7) raw = raw[..(dot + 8)];
            if (TimeSpan.TryParse(raw, CultureInfo.InvariantCulture, out TimeSpan span) && span.TotalSeconds > 0 && double.IsFinite(span.TotalSeconds))
            {
                seconds = span.TotalSeconds;
                return true;
            }
        }
        return false;
    }

    internal void PruneCacheOrphans(IReadOnlyCollection<LibraryEntry> activeEntries, IEnumerable<LibraryEntry> removedEntries, bool fullSweep)
    {
        string healthFolder = Path.Combine(cache, "playback-health");
        foreach (LibraryEntry removed in removedEntries)
        {
            DateTime modifiedUtc = removed.ModifiedUtc ?? removed.CreatedUtc;
            TryDeleteClipCache(cache, removed.Clip.Video, removed.Bytes, modifiedUtc);
            string healthKey = PlaybackHealthStore.VersionOf(removed.Clip.Video, removed.Bytes, modifiedUtc).Key;
            TryDeleteFile(Path.Combine(healthFolder, healthKey + ".json"));
            _failedProbes.TryRemove(removed.Clip.Video, out _);
        }
        if (!fullSweep || !Directory.Exists(cache)) return;
        var validCacheKeys = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        var validHealthKeys = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        foreach (LibraryEntry entry in activeEntries)
        {
            DateTime modifiedUtc = entry.ModifiedUtc ?? entry.CreatedUtc;
            string fullPath = Path.GetFullPath(entry.Clip.Video);
            validCacheKeys.Add(CacheKey(fullPath, entry.Bytes, modifiedUtc));
            validHealthKeys.Add(PlaybackHealthStore.VersionOf(fullPath, entry.Bytes, modifiedUtc).Key);
        }
        DateTime staleCutoff = DateTime.UtcNow.AddMinutes(-5);
        try
        {
            foreach (string file in Directory.EnumerateFiles(cache))
            {
                string name = Path.GetFileName(file);
                if (name.Equals("catalog-v1.json", StringComparison.OrdinalIgnoreCase)) continue;
                if (name.EndsWith(".tmp", StringComparison.OrdinalIgnoreCase) || name.EndsWith(".tmp.jpg", StringComparison.OrdinalIgnoreCase))
                {
                    try { if (File.GetLastWriteTimeUtc(file) < staleCutoff) File.Delete(file); }
                    catch (Exception error) when (error is IOException or UnauthorizedAccessException) { }
                    continue;
                }
                string extension = Path.GetExtension(name);
                if (!extension.Equals(".json", StringComparison.OrdinalIgnoreCase) && !extension.Equals(".jpg", StringComparison.OrdinalIgnoreCase))
                    continue;
                string key = Path.GetFileNameWithoutExtension(name);
                if (IsSha256Hex(key) && !validCacheKeys.Contains(key)) TryDeleteFile(file);
            }
        }
        catch (Exception error) when (error is IOException or UnauthorizedAccessException) { }
        PlaybackHealthStore.PruneOrphans(healthFolder, validHealthKeys);
    }
}
