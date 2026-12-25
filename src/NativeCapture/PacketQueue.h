#pragma once
#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <limits>
#include <vector>
#include <functional>
#include <atomic>
#include <chrono>
#include <deque>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <stdexcept>
#include <exception>
#include <string>
#include <utility>

struct Packet {
    std::vector<unsigned char> bytes;
    uint64_t pts = 0;
    bool key = false;
};

// Потокобезопасный ограниченный пул буферов пакетов: устраняет ежекадровые heap/VirtualAlloc-аллокации
// и не удерживает редкие гигантские всплески битрейта.
class PacketBufferPool {
    mutable std::mutex mutex;
    std::vector<std::vector<unsigned char>> buffers;
    size_t pooledBytes = 0;
    uint64_t reuses = 0;
    size_t maxBufferCapacity;
    size_t maxTotalBytes;
    size_t maxBuffers;

public:
    struct Stats {
        size_t pooledBuffers = 0;
        size_t pooledBytes = 0;
        uint64_t reuses = 0;
    };

    PacketBufferPool(size_t maxSingleCapacity, size_t maxRetainedBytes, size_t maxBufferCount)
        : maxBufferCapacity(maxSingleCapacity), maxTotalBytes(maxRetainedBytes), maxBuffers(maxBufferCount) {
        buffers.reserve(maxBuffers);
    }

    std::vector<unsigned char> acquire(size_t requiredBytes) {
        if (!requiredBytes) return {};
        if (requiredBytes > maxBufferCapacity) {
            std::vector<unsigned char> spike;
            spike.reserve(requiredBytes);
            return spike;
        }

        constexpr size_t granularity = 64 * 1024;
        size_t reserveSize = requiredBytes;
        if (maxBufferCapacity >= granularity) {
            const size_t rounded = ((requiredBytes + granularity - 1) / granularity) * granularity;
            reserveSize = (std::min)(maxBufferCapacity, rounded);
        }

        std::vector<unsigned char> upgraded;
        bool needReserve = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            size_t bestIndex = buffers.size();
            size_t bestCap = (std::numeric_limits<size_t>::max)();
            for (size_t i = 0; i < buffers.size(); i++) {
                const size_t cap = buffers[i].capacity();
                if (cap >= requiredBytes && cap < bestCap) {
                    bestCap = cap;
                    bestIndex = i;
                }
            }
            if (bestIndex < buffers.size()) {
                std::vector<unsigned char> reused = std::move(buffers[bestIndex]);
                buffers[bestIndex] = std::move(buffers.back());
                buffers.pop_back();
                pooledBytes -= bestCap;
                reuses++;
                reused.clear();
                return reused;
            }
            if (!buffers.empty()) {
                size_t smallestIndex = 0;
                for (size_t i = 1; i < buffers.size(); i++) {
                    if (buffers[i].capacity() < buffers[smallestIndex].capacity()) smallestIndex = i;
                }
                upgraded = std::move(buffers[smallestIndex]);
                pooledBytes -= upgraded.capacity();
                buffers[smallestIndex] = std::move(buffers.back());
                buffers.pop_back();
                needReserve = true;
            }
        }
        upgraded.clear();
        if (needReserve || upgraded.capacity() < reserveSize) upgraded.reserve(reserveSize);
        return upgraded;
    }

    void release(std::vector<unsigned char>&& buffer) noexcept {
        const size_t cap = buffer.capacity();
        buffer.clear();
        if (cap == 0 || cap > maxBufferCapacity || maxBuffers == 0 || cap > maxTotalBytes) return;
        std::lock_guard<std::mutex> lock(mutex);
        if (buffers.size() >= maxBuffers || pooledBytes + cap > maxTotalBytes) return;
        try {
            buffers.push_back(std::move(buffer));
            pooledBytes += cap;
        } catch (...) {
        }
    }

    void clear() noexcept {
        std::vector<std::vector<unsigned char>> discarded;
        {
            std::lock_guard<std::mutex> lock(mutex);
            discarded.swap(buffers);
            pooledBytes = 0;
        }
    }

    Stats stats() const {
        std::lock_guard<std::mutex> lock(mutex);
        return { buffers.size(), pooledBytes, reuses };
    }
};

class PacketQueue {
    using Clock = std::chrono::steady_clock;
    static constexpr size_t maxPooledBufferCount = 16;
    static constexpr size_t maxPooledBufferCapacity = 2 * 1024 * 1024;
    static constexpr size_t maxTotalPooledBytes = 8 * 1024 * 1024;

    std::function<void(const Packet&, const std::atomic<bool>&)> sink;
    std::function<void(std::exception_ptr)> notifyFailure;
    std::atomic<bool> stopped = false;
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<Packet> packets;
    std::deque<uint64_t> pendingPts;
    size_t bytes = 0, peakBytes = 0;
    uint64_t accepted = 0, delivered = 0, lastPts = 0;
    size_t maxBytes;
    uint64_t maxSpan;
    std::chrono::milliseconds waitLimit;
    Clock::time_point drainDeadline = (Clock::time_point::max)();
    bool closed = false, writerDone = false, havePts = false;
    std::exception_ptr failure;
    PacketBufferPool bufferPool;
    std::thread writer;

    Clock::time_point waitDeadline() {
        const auto local = Clock::now() + waitLimit;
        return local < drainDeadline ? local : drainDeadline;
    }

    void consume() {
        (void)SetThreadDescription(GetCurrentThread(), L"Rewind packet transport");
        try {
            for (;;) {
                Packet packet;
                {
                    std::unique_lock<std::mutex> lock(mutex);
                    changed.wait(lock, [&] { return closed || stopped || !packets.empty(); });
                    if (stopped) break;
                    if (packets.empty()) break;
                    if (Clock::now() >= drainDeadline) throw std::runtime_error("Transport drain deadline exceeded");
                    packet = std::move(packets.front());
                    packets.pop_front();
                }
                sink(packet, stopped);
                bool recycle = false;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (stopped) break;
                    bytes -= packet.bytes.size();
                    pendingPts.pop_front();
                    delivered++;
                    recycle = true;
                }
                if (recycle) bufferPool.release(std::move(packet.bytes));
                changed.notify_all();
            }
        } catch (...) {
            std::exception_ptr error = std::current_exception();
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (!failure) failure = error;
                closed = true;
                stopped = true;
            }
            // Уведомление снаружи mutex: кодировщик может одновременно ожидать ёмкость очереди.
            if (notifyFailure) {
                try { notifyFailure(error); } catch (...) {}
            }
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            packets.clear();
            pendingPts.clear();
            bytes = 0;
            writerDone = true;
        }
        bufferPool.clear();
        changed.notify_all();
    }

public:
    struct Snapshot {
        size_t bytes, peakBytes, pending;
        uint64_t accepted, delivered;
        bool failed;
        size_t pooledBuffers = 0;
        size_t pooledBytes = 0;
        uint64_t poolReuses = 0;
    };

    PacketQueue(size_t byteLimit, uint64_t spanLimit, std::chrono::milliseconds deadline,
        std::function<void(const Packet&, const std::atomic<bool>&)> target,
        std::function<void(std::exception_ptr)> onFailure = {})
        : sink(std::move(target)),
          notifyFailure(std::move(onFailure)),
          maxBytes(byteLimit),
          maxSpan(spanLimit),
          waitLimit(deadline),
          bufferPool((std::min)(maxPooledBufferCapacity, byteLimit), (std::min)(maxTotalPooledBytes, byteLimit), maxPooledBufferCount) {
        if (!maxBytes || waitLimit.count() <= 0 || !sink)
            throw std::invalid_argument("Invalid transport queue limits or sink");
        writer = std::thread([this] { consume(); });
    }

    std::vector<unsigned char> acquireBuffer(size_t requiredBytes) {
        return bufferPool.acquire(requiredBytes);
    }

    void releaseBuffer(std::vector<unsigned char>&& buffer) noexcept {
        bufferPool.release(std::move(buffer));
    }

    void submit(Packet packet) {
        std::unique_lock<std::mutex> lock(mutex);
        if (packet.bytes.empty() || packet.bytes.size() > maxBytes)
            throw std::runtime_error("Transport packet size outside byte limit");
        if (havePts && packet.pts <= lastPts)
            throw std::runtime_error("Transport PTS must increase");
        if (Clock::now() >= drainDeadline)
            throw std::runtime_error("Transport drain deadline exceeded");
        const auto waitStarted = Clock::now();
        if (!changed.wait_until(lock, waitDeadline(), [&] {
            return failure || closed || stopped ||
                (packet.bytes.size() <= maxBytes - bytes && pendingPts.size() < 256 &&
                    (pendingPts.empty() || packet.pts - pendingPts.front() <= maxSpan));
        })) {
            const auto waitedMs = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - waitStarted).count();
            const bool draining = drainDeadline != (Clock::time_point::max)();
            throw std::runtime_error("Transport capacity deadline exceeded: bytes=" + std::to_string(bytes) + "/" + std::to_string(maxBytes) +
                " pending=" + std::to_string(pendingPts.size()) + "/256 spanPts=" + std::to_string(pendingPts.empty() ? 0 : packet.pts - pendingPts.front()) +
                "/" + std::to_string(maxSpan) + " packetBytes=" + std::to_string(packet.bytes.size()) +
                " waitMs=" + std::to_string(waitLimit.count()) + " waitedMs=" + std::to_string(waitedMs) +
                " draining=" + (draining ? "true" : "false") +
                " accepted=" + std::to_string(accepted) + " delivered=" + std::to_string(delivered) +
                " limit=" + (packet.bytes.size() > maxBytes - bytes ? "bytes" : pendingPts.size() >= 256 ? "packets" : "span"));
        }
        if (failure) std::rethrow_exception(failure);
        if (closed || stopped) throw std::runtime_error("Transport is closed");
        // Один producer; бюджет включает очередь и пакет, уже находящийся у потребителя.
        packets.push_back(std::move(packet));
        try { pendingPts.push_back(packets.back().pts); } catch (...) { packets.pop_back(); throw; }
        bytes += packets.back().bytes.size();
        if (bytes > peakBytes) peakBytes = bytes;
        lastPts = packets.back().pts;
        havePts = true;
        accepted++;
        changed.notify_all();
    }

    void abort(std::exception_ptr error) {
        if (!error) error = std::make_exception_ptr(std::runtime_error("Transport aborted"));
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!failure) failure = error;
            closed = true;
            stopped = true;
        }
        changed.notify_all();
    }

    Snapshot snapshot() {
        const auto poolStats = bufferPool.stats();
        std::lock_guard<std::mutex> lock(mutex);
        return { bytes, peakBytes, pendingPts.size(), accepted, delivered, failure != nullptr,
            poolStats.pooledBuffers, poolStats.pooledBytes, poolStats.reuses };
    }

    void beginDrain() {
        std::lock_guard<std::mutex> lock(mutex);
        if (drainDeadline == (Clock::time_point::max)()) drainDeadline = Clock::now() + waitLimit;
    }

    void waitIdle() {
        std::unique_lock<std::mutex> lock(mutex);
        if (!changed.wait_until(lock, waitDeadline(), [&] { return failure || pendingPts.empty(); }))
            throw std::runtime_error("Transport idle deadline exceeded");
        if (failure) std::rethrow_exception(failure);
    }

    void finish() {
        std::exception_ptr error;
        {
            std::unique_lock<std::mutex> lock(mutex);
            closed = true;
            changed.notify_all();
            if (!stopped && !changed.wait_until(lock, waitDeadline(), [&] { return writerDone || stopped; })) {
                if (!failure) failure = std::make_exception_ptr(std::runtime_error("Transport drain deadline exceeded"));
                stopped = true;
                changed.notify_all();
            }
            // I/O может начаться после первой отмены. Sink проверяет stop перед каждой следующей записью.
            while (!writerDone) {
                lock.unlock();
                CancelSynchronousIo(writer.native_handle());
                lock.lock();
                changed.wait_for(lock, std::chrono::milliseconds(5), [&] { return writerDone; });
            }
            error = failure;
        }
        if (writer.joinable()) writer.join();
        if (error) std::rethrow_exception(error);
    }

    ~PacketQueue() {
        if (writer.joinable()) {
            try { finish(); } catch (...) {}
        }
    }
};
