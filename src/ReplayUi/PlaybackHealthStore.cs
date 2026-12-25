using System.IO;
using System.Security.Cryptography;
using System.Text;
using System.Text.Json;

namespace Rewind.Preview;

internal sealed record PlaybackIssue(double PositionSeconds, string Kind, DateTime CheckedUtc);
internal sealed record PlaybackHealth(string File, long Bytes, DateTime ModifiedUtc, double? RecoveredStartSeconds, PlaybackIssue[] Issues, int Version = 1)
{
    public string Key => Convert.ToHexString(SHA256.HashData(Encoding.UTF8.GetBytes($"{File.ToUpperInvariant()}\n{Bytes}\n{ModifiedUtc.Ticks}")));
}

// Результаты привязаны к версии исходника; оригинальный MP4 остаётся неизменным.
internal sealed class PlaybackHealthStore(string folder)
{
    private static readonly SemaphoreSlim Gate = new(1, 1);
    private static readonly JsonSerializerOptions IndentedJsonOptions = new() { WriteIndented = true };
    private static readonly object KeyCacheGate = new();
    private static readonly Dictionary<string, HashSet<string>> FolderKeyCaches = new(StringComparer.OrdinalIgnoreCase);
    private readonly string _normalizedFolder = Path.GetFullPath(folder);

    public static PlaybackHealth VersionOf(string file)
    {
        var info = new FileInfo(file);
        return new(info.FullName, info.Length, info.LastWriteTimeUtc, null, []);
    }

    public static PlaybackHealth VersionOf(string file, long bytes, DateTime modifiedUtc) =>
        new(Path.GetFullPath(file), bytes, modifiedUtc, null, []);

    public async Task<PlaybackHealth> ReadAsync(string file, CancellationToken cancellation)
    {
        PlaybackHealth version = await Task.Run(() => VersionOf(file), cancellation).ConfigureAwait(false);
        await Gate.WaitAsync(cancellation).ConfigureAwait(false);
        try { return await ReadVersionAsync(version, cancellation).ConfigureAwait(false); }
        finally { Gate.Release(); }
    }

    public async Task<PlaybackHealth> ReadAsync(string file, long bytes, DateTime modifiedUtc, CancellationToken cancellation)
    {
        PlaybackHealth version = VersionOf(file, bytes, modifiedUtc);
        if (!await HasKnownKeyAsync(version.Key, cancellation).ConfigureAwait(false))
            return version with { RecoveredStartSeconds = null, Issues = [] };
        await Gate.WaitAsync(cancellation).ConfigureAwait(false);
        try { return await ReadVersionAsync(version, cancellation).ConfigureAwait(false); }
        finally { Gate.Release(); }
    }

    private async Task<bool> HasKnownKeyAsync(string key, CancellationToken cancellation)
    {
        lock (KeyCacheGate)
        {
            if (FolderKeyCaches.TryGetValue(_normalizedFolder, out HashSet<string>? cached))
                return cached.Contains(key);
        }
        HashSet<string> scanned = await Task.Run(() => ScanFolderKeys(_normalizedFolder), cancellation).ConfigureAwait(false);
        lock (KeyCacheGate)
        {
            if (!FolderKeyCaches.TryGetValue(_normalizedFolder, out HashSet<string>? existing))
            {
                FolderKeyCaches[_normalizedFolder] = scanned;
                existing = scanned;
            }
            return existing.Contains(key);
        }
    }

    private static HashSet<string> ScanFolderKeys(string normalizedFolder)
    {
        var keys = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        if (!Directory.Exists(normalizedFolder)) return keys;
        try
        {
            foreach (string file in Directory.EnumerateFiles(normalizedFolder, "*.json"))
            {
                string key = Path.GetFileNameWithoutExtension(file);
                if (!string.IsNullOrEmpty(key)) keys.Add(key);
            }
        }
        catch (Exception error) when (error is IOException or UnauthorizedAccessException) { }
        return keys;
    }

    private static void MarkKeyPresent(string normalizedFolder, string key)
    {
        lock (KeyCacheGate)
        {
            if (FolderKeyCaches.TryGetValue(normalizedFolder, out HashSet<string>? keys))
                keys.Add(key);
        }
    }

    private static void MarkKeyAbsent(string normalizedFolder, string key)
    {
        lock (KeyCacheGate)
        {
            if (FolderKeyCaches.TryGetValue(normalizedFolder, out HashSet<string>? keys))
                keys.Remove(key);
        }
    }

    public void TryDeleteEntry(string file, long bytes, DateTime modifiedUtc)
    {
        string key = VersionOf(file, bytes, modifiedUtc).Key;
        string path = Path.Combine(_normalizedFolder, key + ".json");
        try { if (System.IO.File.Exists(path)) System.IO.File.Delete(path); }
        catch (Exception error) when (error is IOException or UnauthorizedAccessException) { }
        MarkKeyAbsent(_normalizedFolder, key);
    }

    public static void PruneOrphans(string healthFolder, IReadOnlySet<string> validKeys)
    {
        string normalizedFolder = Path.GetFullPath(healthFolder);
        if (!Directory.Exists(normalizedFolder)) return;
        try
        {
            foreach (string file in Directory.EnumerateFiles(normalizedFolder, "*.json"))
            {
                string key = Path.GetFileNameWithoutExtension(file);
                if (!ReplayLibraryIndex.IsSha256Hex(key) || validKeys.Contains(key)) continue;
                try { System.IO.File.Delete(file); MarkKeyAbsent(normalizedFolder, key); }
                catch (Exception error) when (error is IOException or UnauthorizedAccessException) { }
            }
        }
        catch (Exception error) when (error is IOException or UnauthorizedAccessException) { }
    }

    private async Task<PlaybackHealth> ReadVersionAsync(PlaybackHealth version, CancellationToken cancellation)
    {
        string path = Path.Combine(_normalizedFolder, version.Key + ".json");
        if (!System.IO.File.Exists(path))
        {
            MarkKeyAbsent(_normalizedFolder, version.Key);
            return version with { RecoveredStartSeconds = null, Issues = [] };
        }
        MarkKeyPresent(_normalizedFolder, version.Key);
        PlaybackHealth? stored = JsonSerializer.Deserialize<PlaybackHealth>(await System.IO.File.ReadAllTextAsync(path, cancellation).ConfigureAwait(false));
        if (stored is null || stored.Version != 1 || string.IsNullOrWhiteSpace(stored.File) || stored.Key != version.Key || stored.Issues is null ||
            stored.RecoveredStartSeconds is double start && (!double.IsFinite(start) || start < 0) ||
            stored.Issues.Any(issue => issue is null || !double.IsFinite(issue.PositionSeconds) || issue.PositionSeconds < 0))
            throw new InvalidDataException(Localization.Text("Message.InvalidPlaybackMetadata"));
        return stored;
    }

    public async Task SaveAsync(PlaybackHealth version, IReadOnlyList<double> failures, double? recoveredStart = null, string failureKind = "unavailable-at-position", bool invalidateKnownStart = true)
    {
        await Gate.WaitAsync().ConfigureAwait(false);
        string? temporary = null;
        try
        {
            PlaybackHealth current;
            try { current = await ReadVersionAsync(version, CancellationToken.None).ConfigureAwait(false); }
            catch (Exception error) when (error is JsonException or InvalidDataException)
            {
                // Неверное содержимое кэша не блокирует запись новых проверенных сведений. I/O-ошибки не маскируем.
                current = version;
            }
            var issues = current.Issues.ToList();
            foreach (double seconds in failures.Where(value => double.IsFinite(value) && value >= 0))
            {
                issues.RemoveAll(issue => issue.Kind == failureKind && Math.Abs(issue.PositionSeconds - seconds) < .005);
                issues.Add(new(seconds, failureKind, DateTime.UtcNow));
            }
            // Не объявляем промежутки между пробами повреждёнными: проверены только отдельные точки.
            double? start = recoveredStart ?? current.RecoveredStartSeconds;
            if (invalidateKnownStart && recoveredStart is null && start is double cached && failures.Any(seconds => Math.Abs(seconds - cached) < .005)) start = null;
            var updated = current with { RecoveredStartSeconds = start, Issues = issues.OrderByDescending(issue => issue.CheckedUtc).Take(128).ToArray() };
            Directory.CreateDirectory(_normalizedFolder);
            string path = Path.Combine(_normalizedFolder, version.Key + ".json");
            temporary = path + "." + Guid.NewGuid().ToString("N") + ".tmp";
            await System.IO.File.WriteAllTextAsync(temporary, JsonSerializer.Serialize(updated, IndentedJsonOptions)).ConfigureAwait(false);
            System.IO.File.Move(temporary, path, overwrite: true);
            MarkKeyPresent(_normalizedFolder, version.Key);
        }
        finally
        {
            try { if (temporary is not null) System.IO.File.Delete(temporary); }
            catch (Exception error) when (error is IOException or UnauthorizedAccessException) { }
            finally { Gate.Release(); }
        }
    }
}
