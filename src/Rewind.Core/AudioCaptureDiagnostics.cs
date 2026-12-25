namespace Rewind.Preview;

public sealed record AudioSourceStatus(string Source, string Device, double Peak, string? Warning,
    bool Connected = false, long Packets = 0, long SignalPackets = 0, AudioBufferMetrics? Buffer = null,
    long Discontinuities = 0, long Reconnects = 0, AudioInputTiming? InputTiming = null);

public sealed record AudioInputTiming(double PacketAgeMilliseconds, double PacketAgeMaximumMilliseconds,
    double ClockOffsetMilliseconds, long EmptyCallbacks, long TimestampFallbacks, long ClockCorrections = 0);

public sealed record AudioTransportMetrics(long WrittenFrames, long Writes, double PendingWriteMilliseconds,
    double PipeWaitMaximumMilliseconds, long PipeWaitEvents, double WakeDelayMaximumMilliseconds, long WakeDelayEvents);

public sealed record AudioCaptureDiagnostics(AudioTransportMetrics Transport, AudioSourceStatus[] Sources)
{
    public static string SourceName(string source) => source switch
    {
        "system" => Localization.Text("Ui.System"), "discord" => "Discord", "microphone" => Localization.Text("Ui.Microphone"), _ => source
    };

    public string Describe()
    {
        string transport =
            Localization.Format("Format.AudioDiagnosticsTransfer", Transport.PendingWriteMilliseconds, Transport.PipeWaitMaximumMilliseconds) + "\n" +
            Localization.Format("Format.AudioDiagnosticsWakeDelay", Transport.WakeDelayMaximumMilliseconds) + "\n" +
            Localization.Text("Message.AudioDiagnosticsSessionScope");
        return transport + string.Concat(Sources.Select(source => source.Buffer is not AudioBufferMetrics buffer ? "" :
            "\n" + Localization.Format("Format.AudioDiagnosticsSource", SourceName(source.Source),
                buffer.BufferedMilliseconds, buffer.CapacityMilliseconds, buffer.PeakBufferedMilliseconds,
                buffer.DroppedMilliseconds, source.Reconnects) +
            (source.InputTiming is AudioInputTiming input
                ? "\n" + Localization.Format("Format.AudioDiagnosticsInputTiming", input.PacketAgeMaximumMilliseconds, input.ClockCorrections)
                : ""))) +
            "\n" + Localization.Text("Message.AudioDiagnosticsQueueNote");
    }
}
