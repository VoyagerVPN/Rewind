using Rewind.DiskBuffer;
using Rewind.Preview;
using Xunit;

namespace ReplayUiChecks;

public sealed class ReplayIntervalsNamingAndBufferTests
{
    [Fact]
    public void ReplayHotkeyDurationStepsThroughConfiguredMarkers()
    {
        var hotkeyIntervals = new ReplayIntervals(300, [30, 90, 300], 90);
        var durationSelection = new ReplayDurationSelection(hotkeyIntervals);

        Assert.Equal(90, durationSelection.Seconds);
        Assert.True(durationSelection.Step(-1));
        Assert.Equal(30, durationSelection.Seconds);
        Assert.False(durationSelection.Step(-1));
        Assert.True(durationSelection.Step(1));
        Assert.Equal(90, durationSelection.Seconds);
        Assert.True(durationSelection.Step(1));
        Assert.Equal(300, durationSelection.Seconds);
        Assert.False(durationSelection.Step(1));
        Assert.Equal(90, new ReplayDurationSelection(hotkeyIntervals).Seconds);
    }

    [Fact]
    public void ReplayHotkeyCancelBlocksSaveOnAltReleaseAndAllowsNextSave()
    {
        var hotkeyIntervals = new ReplayIntervals(300, [30, 90, 300], 90);
        var cancelledSelection = new ReplayDurationSelection(hotkeyIntervals);
        cancelledSelection.Step(-1);
        cancelledSelection.Cancel();

        var nextSelection = new ReplayDurationSelection(hotkeyIntervals);
        Assert.Null(cancelledSelection.Complete());
        Assert.Equal(90, nextSelection.Complete());
        Assert.Null(nextSelection.Complete());
    }

    [Fact]
    public void ReplayHotkeyHoldsOriginalHistoryWhileBufferKeepsRolling()
    {
        using var temp = new TempDirectory("rewind-replay-hold");
        temp.EnsureCreated();
        var buffer = new DiskReplayBuffer(temp.Path, TimeSpan.FromSeconds(4));

        void CloseSegment(int second)
        {
            string file = temp.Combine(second + ".mkv");
            File.WriteAllText(file, "segment");
            buffer.RegisterClosedSegment(new MediaSegment(file, TimeSpan.FromSeconds(second), TimeSpan.FromSeconds(second + 1)));
        }

        CloseSegment(0);
        CloseSegment(1);
        using (buffer.HoldRange(TimeSpan.Zero, TimeSpan.FromSeconds(3)))
        {
            for (int second = 2; second < 10; second++) CloseSegment(second);
            using ReplayLease replay = buffer.Reserve(TimeSpan.FromSeconds(3), TimeSpan.FromSeconds(2));
            Assert.Equal(["1.mkv", "2.mkv"], replay.Segments.Select(segment => Path.GetFileName(segment.Path)));
            Assert.False(File.Exists(temp.Combine("3.mkv")));
        }

        Assert.False(File.Exists(temp.Combine("1.mkv")));
        CloseSegment(10);
        using ReplayLease nextReplay = buffer.Reserve(TimeSpan.FromSeconds(11), TimeSpan.FromSeconds(1));
        MediaSegment single = Assert.Single(nextReplay.Segments);
        Assert.Equal("10.mkv", Path.GetFileName(single.Path));
    }

    [Fact]
    public void FilenameSizePlaceholderFormatsCompletedFileSize()
    {
        var nameTime = new DateTime(2026, 10, 23, 14, 5, 9, 120);
        Assert.Equal("Game 1.5 МБ 2.mp4", ReplayFileName.Format("{app} {size} {screen}", "Game", nameTime, 90, 1, "2", sizeBytes: 1572864));
        Assert.Equal("1.5 КБ.mp4", ReplayFileName.Format("{size}", "Game", nameTime, 90, 1, "1", sizeBytes: 1536));
        Assert.Equal("1.5 ГБ.mp4", ReplayFileName.Format("{size}", "Game", nameTime, 90, 1, "1", sizeBytes: 1610612736));
        ReplayFileName.Validate("{app} {size}");
    }

    [Fact]
    public void FilenameConstructorAndSafePath()
    {
        var nameTime = new DateTime(2026, 10, 23, 14, 5, 9, 120);
        Assert.Equal("Desktop 2026.10.23 - 14.05.09.12.DVR.mp4", ReplayFileName.Format(ReplayFileName.DefaultFormat, "Desktop", nameTime, 90, 1, "1"));
        Assert.Equal("Deadlock_007_01-30_2.mp4", ReplayFileName.Format("{app}_{n:000}_{duration}_{screen}", "Deadlock", nameTime, 90, 7, "2"));
        Assert.Throws<ArgumentException>(() => ReplayFileName.Validate("../{app}"));
    }

    [Fact]
    public void CollidingFilenamesNeverReplaceClips()
    {
        using var temp = new TempDirectory("rewind-names");
        var nameTime = new DateTime(2026, 10, 23, 14, 5, 9, 120);

        string firstName = ReplayFileName.Reserve(temp.Path, ReplayFileName.DefaultFormat, "Desktop", nameTime, 90, "1", false);
        File.WriteAllText(firstName, "original");
        string secondName = ReplayFileName.Reserve(temp.Path, ReplayFileName.DefaultFormat, "Desktop", nameTime, 90, "1", false);

        Assert.NotEqual(firstName, secondName);
        Assert.Equal("original", File.ReadAllText(firstName));
    }

    [Fact]
    public void FilenameRejectsDosNamesAndClampsLongPaths()
    {
        Assert.Throws<ArgumentException>(() => ReplayFileName.Validate("CON"));

        using var temp = new TempDirectory("rewind-long");
        string longClipDir = temp.Combine(new string('a', 60), new string('b', 60));
        Directory.CreateDirectory(longClipDir);

        string reservedPath = ReplayFileName.Reserve(longClipDir, new string('x', 200), "Desktop", new DateTime(2026, 12, 22, 12, 0, 0), 90, "Monitor 1", multiple: true);
        Assert.True(reservedPath.Length < 260, $"Expected reserved path under 260 chars, got {reservedPath.Length}.");
        File.Delete(Path.ChangeExtension(reservedPath, ".partial.mp4"));
    }

    [Fact]
    public void DefaultMarkerChangesWithoutLosingOtherIntervals()
    {
        var intervals = new ReplayIntervals(600, [90, 300, 600], 300);
        intervals.SetDefault(90);

        Assert.Equal(90, intervals.DefaultSeconds);
        Assert.Equal([90, 300, 600], intervals.Markers);
    }

    [Fact]
    public void ShorterHistoryPreservesMarkersAndPreferredDefault()
    {
        var intervals = new ReplayIntervals(600, [90, 300, 600], 300);
        intervals.SetDefault(90);
        intervals.Resize(120);

        Assert.Equal(120, intervals.MaximumSeconds);
        Assert.Equal([90, 300, 600], intervals.Markers);
        Assert.Equal(90, intervals.DefaultSeconds);

        intervals.SetDefault(90);
        intervals.Resize(600);
        intervals.SetDefault(300);
        intervals.Resize(120);
        intervals.Resize(600);

        Assert.Equal(300, intervals.DefaultSeconds);
    }

    [Fact]
    public void MarkerMovePreservesDefaultAndSnapsToFifteenSeconds()
    {
        var intervals = new ReplayIntervals(600, [90, 300, 600], 300);
        intervals.Move(300, 315);

        Assert.Equal(315, intervals.DefaultSeconds);
        Assert.Equal([90, 315, 600], intervals.Markers);

        Assert.Throws<ArgumentException>(() => intervals.Move(315, 600));
        Assert.Equal(315, intervals.DefaultSeconds);

        Assert.Equal(600, ReplayIntervals.Snap(607, 900));
        Assert.Equal(615, ReplayIntervals.Snap(608, 900));
    }

    [Fact]
    public void HiddenMarkersAndPreferredDefaultSurviveRestart()
    {
        using var temp = new TempDirectory("rewind-intervals");
        var savedIntervals = new ReplayIntervals(600, [90, 300, 600], 600);
        savedIntervals.Resize(120);
        string intervalFile = temp.Combine("intervals.json");

        var file = new CaptureSettingsFile(intervalFile);
        file.Save(new CaptureSettings("DISPLAY1", 60, 120, savedIntervals.DefaultSeconds, Path.GetTempPath(),
            ReplayMarkers: savedIntervals.Markers.ToArray(), PreferredReplaySeconds: savedIntervals.PreferredDefaultSeconds));

        CaptureSettings saved = file.Load()!;
        var loaded = new ReplayIntervals(saved.HistorySeconds, saved.ReplayMarkers!, saved.PreferredReplaySeconds ?? saved.ReplaySeconds);
        loaded.Resize(600);

        Assert.Equal(600, loaded.DefaultSeconds);
        Assert.Equal([90, 300, 600], loaded.Markers);
    }

    [Fact]
    public void DiskBufferTracksBytesIncrementally()
    {
        using var temp = new TempDirectory("rewind-bytes");
        temp.EnsureCreated();
        var trackedBuffer = new DiskReplayBuffer(temp.Path, TimeSpan.FromSeconds(4));

        string s1 = temp.Combine("seg1.ts");
        string s2 = temp.Combine("seg2.ts");
        string s3 = temp.Combine("seg3.ts");
        File.WriteAllBytes(s1, new byte[1200]);
        File.WriteAllBytes(s2, new byte[1800]);
        File.WriteAllBytes(s3, new byte[2000]);

        trackedBuffer.RegisterClosedSegment(new MediaSegment(s1, TimeSpan.Zero, TimeSpan.FromSeconds(2)));
        trackedBuffer.RegisterClosedSegment(new MediaSegment(s2, TimeSpan.FromSeconds(2), TimeSpan.FromSeconds(4)));
        Assert.Equal(3000, trackedBuffer.TotalBytes);

        trackedBuffer.RegisterClosedSegment(new MediaSegment(s3, TimeSpan.FromSeconds(4), TimeSpan.FromSeconds(6)));
        Assert.Equal(3800, trackedBuffer.TotalBytes);
        Assert.False(File.Exists(s1));
    }

    [Fact]
    public void ReplayExportUsesMp4ExtensionAndAlignsReservedMoovToOneMiB()
    {
        Assert.Equal("mp4", ReplayExport.Extension);

        const long oneMiB = 1024L * 1024;
        long minReserve = ReplayExport.ReserveMoovBytes(1, 30, 0);
        long maxReserve = ReplayExport.ReserveMoovBytes(900, 120, 3);

        Assert.True(minReserve >= oneMiB);
        Assert.Equal(0, minReserve % oneMiB);
        Assert.Equal(0, maxReserve % oneMiB);
        Assert.True(maxReserve > minReserve);
    }

    [Fact]
    public void DiskBufferContinuousTimelineBridgesVfrGapsAndPreservesHeldMp4Segments()
    {
        using var temp = new TempDirectory("rewind-continuous-mp4");
        temp.EnsureCreated();

        void WritePart(string name, int bytes) => File.WriteAllBytes(temp.Combine(name), new byte[bytes]);

        WritePart("part00000000.mp4", 1000);
        WritePart("part00000001.mp4", 1500);
        WritePart("part00000002.mp4", 2000);

        // Without continuousTimeline a 50 ms boundary gap breaks Reserve across segments.
        var gappedBuffer = new DiskReplayBuffer(temp.Path, TimeSpan.FromSeconds(10), continuousTimeline: false);
        gappedBuffer.RegisterClosedSegment(new MediaSegment(temp.Combine("part00000000.mp4"), TimeSpan.FromSeconds(0.05), TimeSpan.FromSeconds(2.0)));
        gappedBuffer.RegisterClosedSegment(new MediaSegment(temp.Combine("part00000001.mp4"), TimeSpan.FromSeconds(2.05), TimeSpan.FromSeconds(4.05)));
        Assert.Throws<InvalidOperationException>(() => gappedBuffer.Reserve(TimeSpan.FromSeconds(3.5), TimeSpan.FromSeconds(3.0)));

        var buffer = new DiskReplayBuffer(temp.Path, TimeSpan.FromSeconds(4), continuousTimeline: true);
        buffer.RegisterClosedSegment(new MediaSegment(temp.Combine("part00000000.mp4"), TimeSpan.FromSeconds(0.05), TimeSpan.FromSeconds(2.0)));
        buffer.RegisterClosedSegment(new MediaSegment(temp.Combine("part00000001.mp4"), TimeSpan.FromSeconds(2.05), TimeSpan.FromSeconds(4.05)));
        Assert.Equal(2500, buffer.TotalBytes);

        using (buffer.HoldRange(TimeSpan.FromSeconds(0.05), TimeSpan.FromSeconds(4.05)))
        {
            buffer.RegisterClosedSegment(new MediaSegment(temp.Combine("part00000002.mp4"), TimeSpan.FromSeconds(4.10), TimeSpan.FromSeconds(6.10)));
            WritePart("part00000003.mp4", 2500);
            buffer.RegisterClosedSegment(new MediaSegment(temp.Combine("part00000003.mp4"), TimeSpan.FromSeconds(6.10), TimeSpan.FromSeconds(8.10)));
            Assert.True(File.Exists(temp.Combine("part00000000.mp4")));

            using ReplayLease lease = buffer.Reserve(TimeSpan.FromSeconds(4.05), TimeSpan.FromSeconds(4.0));
            Assert.Equal(["part00000000.mp4", "part00000001.mp4"], lease.Segments.Select(segment => Path.GetFileName(segment.Path)));
            Assert.Equal(TimeSpan.FromSeconds(2.05), lease.Segments[0].End);
        }

        Assert.False(File.Exists(temp.Combine("part00000000.mp4")));
        Assert.False(File.Exists(temp.Combine("part00000001.mp4")));
        Assert.Equal(4500, buffer.TotalBytes);
    }
}
