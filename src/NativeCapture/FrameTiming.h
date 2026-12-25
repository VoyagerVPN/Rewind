#pragma once
#include <cstdint>
#include <array>
#include <algorithm>
#include <mutex>

// Все времена изображения абсолютные QPC в 100 нс; PTS остаётся относительным к epoch.
struct ImageStamp {
    uint64_t sequence = 0;
    int64_t compositor100ns = 0, received100ns = 0, prepared100ns = 0;
    bool gpuDirty = true;
};
struct ImageTiming {
    uint64_t pts = 0, sequence = 0;
    int64_t compositorDelta100ns = 0, receivedAge100ns = 0, preparedAge100ns = 0, encode100ns = 0, outputLag100ns = 0;
    bool compositorKnown = false;
    int64_t source100ns = 0, received100ns = 0, prepared100ns = 0, submitted100ns = 0, output100ns = 0;
};
inline ImageTiming measureImageTiming(ImageStamp stamp, uint64_t pts, int64_t epoch, int64_t submitted, int64_t output) {
    // Смещение метки композитора сохраняется со знаком: это не физическая задержка дисплея.
    return {
        pts,
        stamp.sequence,
        stamp.compositor100ns ? output - stamp.compositor100ns : 0,
        stamp.received100ns ? output - stamp.received100ns : 0,
        stamp.prepared100ns ? output - stamp.prepared100ns : 0,
        output - submitted,
        output - epoch - (int64_t)pts,
        stamp.compositor100ns != 0,
        stamp.compositor100ns,
        stamp.received100ns,
        stamp.prepared100ns,
        submitted,
        output
    };
}

class ImageTimingWindow {
    std::mutex mutex;
    std::array<ImageTiming, 512> values{};
    uint64_t count = 0, negative = 0;
    size_t cursor = 0, stored = 0;

    static double percentileInPlace(std::array<int64_t, 512>& sorted, size_t length) {
        if (!length) return 0.0;
        size_t index = (length - 1) * 95 / 100;
        std::nth_element(sorted.begin(), sorted.begin() + index, sorted.begin() + length);
        return sorted[index] / 10000.0;
    }

public:
    static constexpr size_t capacity = 512;
    struct Snapshot {
        uint64_t count = 0, negativeCompositorOffsets = 0;
        size_t stored = 0, compositorSamples = 0;
        ImageTiming last;
        double compositorMinMs = 0, compositorP95Ms = 0, receivedP95Ms = 0, preparedP95Ms = 0, encodeP95Ms = 0, lagP95Ms = 0;
    };

    void record(ImageTiming value) {
        if (!value.sequence) return;
        std::lock_guard<std::mutex> lock(mutex);
        values[cursor] = value;
        cursor = (cursor + 1) % capacity;
        stored = (std::min)(stored + 1, capacity);
        count++;
        if (value.compositorKnown && value.compositorDelta100ns < 0) negative++;
    }

    Snapshot snapshot() {
        Snapshot result;
        std::array<int64_t, 512> known{};
        std::array<int64_t, 512> received{};
        std::array<int64_t, 512> prepared{};
        std::array<int64_t, 512> encode{};
        std::array<int64_t, 512> lag{};
        size_t knownLength = 0;
        {
            std::lock_guard<std::mutex> lock(mutex);
            result.count = count;
            result.negativeCompositorOffsets = negative;
            result.stored = stored;
            if (!stored) return result;
            result.last = values[(cursor + capacity - 1) % capacity];
            for (size_t i = 0; i < stored; i++) {
                const ImageTiming& sample = values[i];
                if (sample.compositorKnown) known[knownLength++] = sample.compositorDelta100ns;
                received[i] = sample.receivedAge100ns;
                prepared[i] = sample.preparedAge100ns;
                encode[i] = sample.encode100ns;
                lag[i] = sample.outputLag100ns;
            }
        }
        result.compositorSamples = knownLength;
        if (knownLength) {
            int64_t minimum = known[0];
            for (size_t i = 1; i < knownLength; i++) minimum = (std::min)(minimum, known[i]);
            result.compositorMinMs = minimum / 10000.0;
        }
        result.compositorP95Ms = percentileInPlace(known, knownLength);
        result.receivedP95Ms = percentileInPlace(received, result.stored);
        result.preparedP95Ms = percentileInPlace(prepared, result.stored);
        result.encodeP95Ms = percentileInPlace(encode, result.stored);
        result.lagP95Ms = percentileInPlace(lag, result.stored);
        return result;
    }
};
