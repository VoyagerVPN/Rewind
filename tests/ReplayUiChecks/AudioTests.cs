using Rewind.Preview;
using Xunit;

namespace ReplayUiChecks;

public sealed class AudioTests
{
    [Fact]
    public void AudioPacketTimestampsDoNotCreateGapsOrOverlapFromQpcJitter()
    {
        var packetTimeline = new AudioPacketTimeline(0);
        Assert.Equal(480, packetTimeline.Position(1000, 100000, 240, false));
        Assert.Equal(720, packetTimeline.Position(1240, 150104, 240, false));
        Assert.Equal(960, packetTimeline.Position(1480, 199896, 240, false));
    }

    [Fact]
    public void EmptyAudioCallbackDoesNotResetSourceClock()
    {
        var emptyPacketTimeline = new AudioPacketTimeline(0);
        emptyPacketTimeline.Position(1000, 100000, 240, false);
        Assert.Equal(720, emptyPacketTimeline.Position(0, 0, 0, false));
        Assert.Equal(720, emptyPacketTimeline.Position(1240, 150104, 240, false));
    }

    [Fact]
    public void DeviceClockJumpRecoversToSharedAudioTimeline()
    {
        var changedDeviceClock = new AudioPacketTimeline(0);
        changedDeviceClock.Position(0, 100000, 480, false);
        Assert.Equal(3840, changedDeviceClock.Position(480, 800000, 480, true));
    }

    [Fact]
    public void IsolatedTimestampOutlierDoesNotInventAudioLoss()
    {
        var jitteredClock = new AudioPacketTimeline(0);
        jitteredClock.Position(0, 100000, 480, false);
        Assert.Equal(960, jitteredClock.Position(480, 300000, 480, false));
        Assert.Equal(1440, jitteredClock.Position(960, 300000, 480, false));
    }

    [Fact]
    public void SustainedDeviceClockShiftResynchronizesWithoutFollowingSingleOutliers()
    {
        var driftingClock = new AudioPacketTimeline(0);
        driftingClock.Position(0, 100000, 480, false);
        long resynchronized = 0;
        for (int packet = 1; packet <= 8; packet++)
            resynchronized = driftingClock.Position(packet * 480, (packet * 10 + 70) * 10000, 480, false);
        Assert.Equal(7200, resynchronized);
        Assert.Equal(1, driftingClock.Corrections);
    }

    [Fact]
    public void AudioTimelineResyncsImmediatelyAfterLongSilence()
    {
        var silenceJumpTimeline = new AudioPacketTimeline(0);
        long p0 = silenceJumpTimeline.Position(0, 10_000_000, 480, false);
        long pAfterSilence = silenceJumpTimeline.Position(0, 60_000_000, 480, false);
        Assert.Equal(48_000, p0);
        Assert.Equal(288_000, pAfterSilence);
    }

    [Fact]
    public void AudioPreservesEverySampleAcross1500MsConsumerPause()
    {
        // Потребитель может остановиться на 1,5 с, затем получить исходный звук без сдвига.
        var delayedAudio = new AudioTimelineBuffer();
        byte[] bufferedAudio = new byte[72000 * 8];
        for (int frame = 0; frame < 72000; frame++)
            BitConverter.TryWriteBytes(bufferedAudio.AsSpan(frame * 8), frame + 1);
        delayedAudio.Write(0, bufferedAudio);
        byte[] recoveredAudio = new byte[bufferedAudio.Length];
        delayedAudio.Read(0, recoveredAudio);

        Assert.Equal(bufferedAudio, recoveredAudio);
        Assert.Equal(0, delayedAudio.Metrics.DroppedFrames);
    }

    [Fact]
    public void AudioOverflowIsBoundedCountedAndDoesNotShiftLaterAudio()
    {
        var boundedAudio = new AudioTimelineBuffer();
        byte[] threeSeconds = Enumerable.Repeat((byte)0x5a, 144000 * 8).ToArray();
        boundedAudio.Write(0, threeSeconds);

        Assert.Equal(96000, boundedAudio.Metrics.BufferedFrames);
        Assert.Equal(48000, boundedAudio.Metrics.DroppedFrames);
        Assert.Equal(1, boundedAudio.Metrics.OverflowEvents);

        byte[] withGap = new byte[threeSeconds.Length];
        boundedAudio.Read(0, withGap);
        byte[] afterGap = [1, 2, 3, 4, 5, 6, 7, 8];
        boundedAudio.Write(144000, afterGap);
        byte[] nextFrame = new byte[8];
        boundedAudio.Read(144000, nextFrame);

        Assert.False(withGap.AsSpan(0, 96000 * 8).ContainsAnyExcept((byte)0x5a));
        Assert.False(withGap.AsSpan(96000 * 8).ContainsAnyExcept((byte)0));
        Assert.Equal(afterGap, nextFrame);
        Assert.Equal(48000, boundedAudio.Metrics.MissingFrames);
    }

    [Fact]
    public void AudioTimelineRingReusesStorageWithoutStaleSamples()
    {
        var silentAudio = new AudioTimelineBuffer(480);
        silentAudio.Write(0, Enumerable.Repeat((byte)255, 480 * 8).ToArray(), silent: true);
        byte[] silentPacket = new byte[480 * 8];
        silentAudio.Read(0, silentPacket);
        silentAudio.Write(480, Enumerable.Repeat((byte)17, 480 * 8).ToArray());
        silentAudio.Read(480, silentPacket);

        Assert.All(silentPacket, value => Assert.Equal((byte)17, value));
        Assert.Equal(0, silentAudio.Metrics.DroppedFrames);
        Assert.Equal(0, silentAudio.Metrics.BufferedFrames);
    }

    [Fact]
    public void AudioMeterRetainsShortPeaksUsesDecibelsAndDecays()
    {
        var meter = new AudioLevelEnvelope();
        meter.Observe(0.1, TimeSpan.Zero);
        meter.Observe(0, TimeSpan.FromMilliseconds(20));

        Assert.True(meter.Read(TimeSpan.FromMilliseconds(40)) >= 0.099);
        Assert.True(AudioLevelEnvelope.Fill(0.1) >= 0.65);
        Assert.Equal(0, AudioLevelEnvelope.Fill(0));
        Assert.True(meter.Read(TimeSpan.FromSeconds(1)) < 0.02);
        Assert.True(meter.Read(TimeSpan.FromSeconds(3)) <= 0.001);
    }

    [Fact]
    public void ChangingDiscordGainDoesNotChangeOtherSources()
    {
        var mix = new AudioMix { Master = 0.5 };
        mix.SetSource(1, 0.25);

        Assert.Equal(0.125, mix.EffectiveGain(1), precision: 6);
        Assert.Equal(0.5, mix.EffectiveGain(0), precision: 6);
        Assert.Equal(0.5, mix.EffectiveGain(2), precision: 6);
    }
}

[Collection(LocalizationCollection.Name)]
public sealed class AudioDiagnosticsTests
{
    [Fact]
    public void AudioDiagnosticsDistinguishCurrentDelaySessionMaximumAndLosses()
    {
        Localization.SetLanguage("ru");
        var boundedAudio = new AudioTimelineBuffer();
        byte[] threeSeconds = Enumerable.Repeat((byte)0x5a, 144000 * 8).ToArray();
        boundedAudio.Write(0, threeSeconds);
        byte[] withGap = new byte[threeSeconds.Length];
        boundedAudio.Read(0, withGap);

        var audioDiagnostics = new AudioCaptureDiagnostics(
            new AudioTransportMetrics(144000, 300, 0, 1500, 1, 12, 0),
            [new AudioSourceStatus("system", "test", 0, null, true, Buffer: boundedAudio.Metrics)]);
        string diagnosticText = audioDiagnostics.Describe();

        Assert.Contains("сейчас 0 мс", diagnosticText, StringComparison.Ordinal);
        Assert.Contains("максимум 1500 мс", diagnosticText, StringComparison.Ordinal);
        Assert.Contains("потери 1000 мс", diagnosticText, StringComparison.Ordinal);
        Assert.Contains("за текущий сеанс", diagnosticText, StringComparison.Ordinal);
    }
}
