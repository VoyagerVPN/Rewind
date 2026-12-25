using System.IO;

namespace Rewind.DiskBuffer;

public sealed record MediaSegment(string Path, TimeSpan Start, TimeSpan End);

public sealed class DiskReplayBuffer(string root, TimeSpan history, bool continuousTimeline = false)
{
    private static readonly TimeSpan HoldBoundaryTolerance = TimeSpan.FromMilliseconds(1);
    private readonly object _gate = new();
    private readonly List<Entry> _entries = [];
    private readonly List<Entry> _pendingDelete = [];
    private readonly List<RangeHold> _holds = [];
    private TimeSpan _latestEnd;
    private long _totalBytes;

    public long TotalBytes
    {
        get { lock (_gate) return _totalBytes; }
    }

    public long TrackedBytes => TotalBytes;

    public void RegisterClosedSegment(MediaSegment segment)
    {
        string path = System.IO.Path.GetFullPath(segment.Path);
        string relative = System.IO.Path.GetRelativePath(Root, path);
        if (relative == ".." || relative.StartsWith(".." + System.IO.Path.DirectorySeparatorChar, StringComparison.Ordinal) ||
            System.IO.Path.IsPathRooted(relative))
            throw new ArgumentException("Segment must be a regular file inside the buffer root.", nameof(segment));
        var info = new FileInfo(path);
        if ((info.Attributes & FileAttributes.ReparsePoint) != 0)
            throw new ArgumentException("Segment must be a regular file inside the buffer root.", nameof(segment));
        long bytes = info.Length;
        List<Entry>? toDelete;
        lock (_gate)
        {
            // В непрерывном VFR-потоке последний кадр держится до начала следующего файла.
            // Отсутствующие последовательности файлов проверяет владелец манифеста.
            if (continuousTimeline && _entries.Count > 0 && _entries[^1].Segment.End < segment.Start)
                _entries[^1].Segment = _entries[^1].Segment with { End = segment.Start };
            _entries.Add(new Entry(segment with { Path = path }, bytes));
            _totalBytes += bytes;
            _latestEnd = segment.End > _latestEnd ? segment.End : _latestEnd;
            toDelete = CollectPruneCandidatesLocked();
        }
        DeletePruneCandidates(toDelete);
    }

    public ReplayLease Reserve(TimeSpan end, TimeSpan duration)
    {
        lock (_gate)
        {
            TimeSpan start = end - duration;
            if (duration <= TimeSpan.Zero || end > _latestEnd ||
                start < _latestEnd - History && !_holds.Any(hold => hold.Start - HoldBoundaryTolerance <= start && end <= hold.End + HoldBoundaryTolerance))
                throw new InvalidOperationException("Requested history is not available.");
            Entry[] selected = _entries.Where(entry => entry.Segment.Start < end && entry.Segment.End > start)
                .OrderBy(entry => entry.Segment.Start).ToArray();
            if (selected.Length == 0 || selected[0].Segment.Start > start || selected[^1].Segment.End < end)
                throw new InvalidOperationException("Requested history is not available.");
            for (int index = 1; index < selected.Length; index++)
                if (selected[index].Segment.Start - selected[index - 1].Segment.End > TimeSpan.FromMilliseconds(1))
                    throw new InvalidOperationException("Requested history contains a gap.");
            foreach (Entry entry in selected)
                entry.Leases++;
            return new ReplayLease(selected.Select(entry => entry.Segment).ToArray(), () => Release(selected));
        }
    }

    public IDisposable HoldRange(TimeSpan start, TimeSpan end)
    {
        if (start >= end) throw new ArgumentException("The held replay range must be positive.");
        lock (_gate)
        {
            var hold = new RangeHold(this, start, end);
            _holds.Add(hold);
            return hold;
        }
    }

    private void Release(IReadOnlyList<Entry> entries)
    {
        List<Entry>? toDelete;
        lock (_gate)
        {
            foreach (Entry entry in entries)
                entry.Leases--;
            toDelete = CollectPruneCandidatesLocked();
        }
        DeletePruneCandidates(toDelete);
    }

    private List<Entry>? CollectPruneCandidatesLocked()
    {
        List<Entry>? candidates = null;
        if (_pendingDelete.Count > 0)
        {
            candidates = new List<Entry>(_pendingDelete);
            _pendingDelete.Clear();
        }
        // Сохранение удерживает нужные фрагменты, даже если обычная история уже сдвинулась.
        TimeSpan cutoff = _latestEnd - History;
        for (int index = _entries.Count - 1; index >= 0; index--)
        {
            Entry entry = _entries[index];
            if (entry.Leases != 0 || entry.Segment.End > cutoff ||
                _holds.Any(hold => entry.Segment.Start < hold.End && entry.Segment.End >= hold.Start))
                continue;
            _entries.RemoveAt(index);
            candidates ??= [];
            candidates.Add(entry);
        }
        return candidates;
    }

    private void DeletePruneCandidates(List<Entry>? candidates)
    {
        if (candidates is null || candidates.Count == 0) return;
        long removedBytes = 0;
        List<Entry>? retry = null;
        foreach (Entry entry in candidates)
        {
            try
            {
                File.Delete(entry.Segment.Path);
                removedBytes += entry.Bytes;
            }
            catch (Exception error) when ((error is IOException io && (io.HResult & 0xFFFF) is 2 or 32 or 33) || error is UnauthorizedAccessException)
            {
                if (error is IOException notFound && (notFound.HResult & 0xFFFF) == 2 && !File.Exists(entry.Segment.Path))
                {
                    removedBytes += entry.Bytes;
                }
                else
                {
                    // Чужой читатель или антивирус может ненадолго блокировать удаление; повторим на следующем обороте.
                    retry ??= [];
                    retry.Add(entry);
                }
            }
        }
        if (removedBytes > 0 || retry is not null)
        {
            lock (_gate)
            {
                _totalBytes = Math.Max(0, _totalBytes - removedBytes);
                if (retry is not null) _pendingDelete.AddRange(retry);
            }
        }
    }

    private sealed class RangeHold(DiskReplayBuffer buffer, TimeSpan start, TimeSpan end) : IDisposable
    {
        public TimeSpan Start => start;
        public TimeSpan End => end;

        public void Dispose()
        {
            List<Entry>? toDelete = null;
            lock (buffer._gate)
            {
                if (buffer._holds.Remove(this)) toDelete = buffer.CollectPruneCandidatesLocked();
            }
            buffer.DeletePruneCandidates(toDelete);
        }
    }

    private sealed class Entry(MediaSegment segment, long bytes)
    {
        public MediaSegment Segment { get; set; } = segment;
        public long Bytes { get; } = bytes;
        public int Leases { get; set; }
    }

    public string Root { get; } = System.IO.Path.GetFullPath(root);
    public TimeSpan History { get; } = history;
}

public sealed class ReplayLease(IReadOnlyList<MediaSegment> segments, Action release) : IDisposable
{
    private Action? _release = release;
    public IReadOnlyList<MediaSegment> Segments { get; } = segments;
    public void Dispose() => Interlocked.Exchange(ref _release, null)?.Invoke();
}
