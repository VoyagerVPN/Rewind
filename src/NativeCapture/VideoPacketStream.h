#pragma once
#include <windows.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <stdexcept>

// Codec-agnostic binary frame transport (RWP1) carrying raw NVENC bitstreams
// and full 64-bit QPC-derived 100ns timestamps without MPEG-TS wraparound.
class VideoPacketStream {
    HANDLE output = nullptr;
    uint8_t codec = codecH264;

    void write(const unsigned char* data, size_t length, const std::atomic<bool>* cancelled) {
        if (!output || output == INVALID_HANDLE_VALUE)
            throw std::runtime_error("Capture transport closed");
        while (length) {
            if (cancelled && cancelled->load())
                throw std::runtime_error("Capture transport cancelled");
            const DWORD chunk = (DWORD)(std::min)(length, writeChunkBytes);
            DWORD done = 0;
            if (!WriteFile(output, data, chunk, &done, nullptr) || !done) {
                if (cancelled && cancelled->load())
                    throw std::runtime_error("Capture transport cancelled");
                throw std::runtime_error("Capture transport closed");
            }
            data += done;
            length -= done;
        }
    }

public:
    static constexpr uint32_t magic = 0x31505752U; // "RWP1" little-endian
    static constexpr size_t headerBytes = 20;
    static constexpr size_t writeChunkBytes = 64 * 1024;
    static constexpr uint8_t codecH264 = 1;
    static constexpr uint8_t codecHevc = 2;
    static constexpr uint8_t codecAv1 = 3;
    static constexpr uint8_t flagKeyframe = 1;
    static constexpr uint32_t maxPayloadBytes = 16U * 1024U * 1024U;

    static constexpr bool isValidCodec(uint8_t value) noexcept {
        return value == codecH264 || value == codecHevc || value == codecAv1;
    }

    static std::array<unsigned char, headerBytes> encodeHeader(
        uint8_t videoCodec,
        bool key,
        uint64_t time100ns,
        uint32_t payloadBytes) {
        if (!isValidCodec(videoCodec))
            throw std::invalid_argument("Unsupported video packet stream codec");
        if (payloadBytes == 0 || payloadBytes > maxPayloadBytes)
            throw std::invalid_argument("Video packet payload size outside [1, 16 MiB]");

        std::array<unsigned char, headerBytes> header{};
        header[0] = (unsigned char)(magic & 0xffU);
        header[1] = (unsigned char)((magic >> 8) & 0xffU);
        header[2] = (unsigned char)((magic >> 16) & 0xffU);
        header[3] = (unsigned char)((magic >> 24) & 0xffU);
        header[4] = videoCodec;
        header[5] = key ? flagKeyframe : 0;
        header[6] = 0;
        header[7] = 0;
        for (size_t i = 0; i < 8; i++)
            header[8 + i] = (unsigned char)((time100ns >> (i * 8)) & 0xffULL);
        for (size_t i = 0; i < 4; i++)
            header[16 + i] = (unsigned char)((payloadBytes >> (i * 8)) & 0xffU);
        return header;
    }

    explicit VideoPacketStream(uint8_t videoCodec = codecH264, HANDLE outputHandle = GetStdHandle(STD_OUTPUT_HANDLE))
        : output(outputHandle), codec(videoCodec) {
        if (!isValidCodec(codec))
            throw std::invalid_argument("Unsupported video packet stream codec");
    }

    uint8_t videoCodec() const noexcept { return codec; }

    void frame(const unsigned char* bytes, size_t length, uint64_t time100ns, bool key, const std::atomic<bool>* cancelled = nullptr) {
        if (!bytes || length == 0 || length > maxPayloadBytes)
            throw std::invalid_argument("Video packet payload size outside [1, 16 MiB]");
        const auto header = encodeHeader(codec, key, time100ns, (uint32_t)length);
        // Header and payload are written sequentially in bounded chunks so cancellation stays responsive on full pipes.
        write(header.data(), header.size(), cancelled);
        write(bytes, length, cancelled);
    }
};
