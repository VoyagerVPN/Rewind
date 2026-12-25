namespace Rewind.Preview;

// QPC задаёт общую точку отсчёта, счётчик устройства сохраняет непрерывность соседних пакетов.
public sealed class AudioPacketTimeline(long epochQpc100ns)
{
    private bool _initialized;
    private long _deviceOrigin, _outputOrigin, _lastDevice, _next;
    private int _mismatchPackets, _mismatchDirection;
    public long Corrections { get; private set; }

    public long Position(long deviceFrame, long qpc100ns, int frames, bool discontinuity)
    {
        if (frames == 0) return _next;
        long timestampFrame = (long)Math.Round((qpc100ns - epochQpc100ns) * (48000.0 / 10_000_000));
        long expected = _initialized && deviceFrame == _lastDevice ? _next : _outputOrigin + deviceFrame - _deviceOrigin;
        long difference = timestampFrame - expected;
        long absDifference = Math.Abs(difference);
        if (absDifference > 240)
        {
            int direction = Math.Sign(difference);
            _mismatchPackets = direction == _mismatchDirection ? _mismatchPackets + 1 : 1;
            _mismatchDirection = direction;
        }
        else _mismatchPackets = 0;
        // Большой скачок (>100 мс, например после тишины) ресинхронизируем сразу; малый дрейф сглаживаем гистерезисом.
        if (!_initialized || discontinuity || deviceFrame < _lastDevice || absDifference > 4800 || _mismatchPackets >= 8)
        {
            if (_initialized) Corrections++;
            _deviceOrigin = deviceFrame; _outputOrigin = timestampFrame;
            expected = timestampFrame; _initialized = true;
            _mismatchPackets = 0;
        }
        _lastDevice = deviceFrame; _next = expected + frames;
        return expected;
    }
}
