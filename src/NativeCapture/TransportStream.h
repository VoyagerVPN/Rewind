#pragma once
#include <windows.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <vector>

// Небольшой транспорт для уже сжатого H.264/HEVC: PAT/PMT, PES с PTS и PCR.
// Временные метки идут от общего QPC; исходные пиксели через pipe не передаются.
class TransportStream {
    HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
    unsigned char videoCounter = 0, patCounter = 0, pmtCounter = 0;
    bool first = true;
    std::array<unsigned char, 188> patPacket{};
    std::array<unsigned char, 188> pmtPacket{};
    std::vector<unsigned char> batch;

    static std::array<unsigned char, 188> buildTable(int pid, const unsigned char* section, size_t sectionLength) {
        uint32_t crc = 0xffffffffU;
        for (size_t i = 0; i < sectionLength; i++) {
            crc ^= (uint32_t)section[i] << 24;
            for (int bit = 0; bit < 8; bit++) crc = (crc & 0x80000000U) ? ((crc << 1) ^ 0x04c11db7U) : (crc << 1);
        }
        std::array<unsigned char, 188> packet;
        packet.fill(0xff);
        packet[0] = 0x47;
        packet[1] = (unsigned char)(0x40 | ((pid >> 8) & 0x1f));
        packet[2] = (unsigned char)(pid & 0xff);
        packet[3] = 0x10;
        packet[4] = 0;
        std::memcpy(packet.data() + 5, section, sectionLength);
        packet[5 + sectionLength + 0] = (unsigned char)(crc >> 24);
        packet[5 + sectionLength + 1] = (unsigned char)(crc >> 16);
        packet[5 + sectionLength + 2] = (unsigned char)(crc >> 8);
        packet[5 + sectionLength + 3] = (unsigned char)(crc);
        return packet;
    }

    void write(const unsigned char* data, size_t length, const std::atomic<bool>* cancelled) {
        while (length) {
            if (cancelled && cancelled->load()) throw std::runtime_error("Capture transport cancelled");
            const DWORD chunk = (DWORD)(std::min)(length, (size_t)0x7fffffffU);
            DWORD done = 0;
            if (!WriteFile(output, data, chunk, &done, nullptr) || !done)
                throw std::runtime_error("Capture transport closed");
            data += done;
            length -= done;
        }
    }

public:
    static constexpr unsigned char streamTypeH264 = 0x1b;
    static constexpr unsigned char streamTypeHevc = 0x24;

    explicit TransportStream(unsigned char streamType = streamTypeH264) {
        if (streamType != streamTypeH264 && streamType != streamTypeHevc)
            throw std::invalid_argument("Unsupported MPEG-TS video stream type; AV1 requires fMP4 transport");
        static constexpr unsigned char patSection[] = { 0, 0xb0, 13, 0, 1, 0xc1, 0, 0, 0, 1, 0xe0, 0x20 };
        const unsigned char pmtSection[] = { 2, 0xb0, 18, 0, 1, 0xc1, 0, 0, 0xe1, 0, 0xf0, 0, streamType, 0xe1, 0, 0xf0, 0 };
        patPacket = buildTable(0, patSection, sizeof(patSection));
        pmtPacket = buildTable(0x20, pmtSection, sizeof(pmtSection));
    }

    void frame(const unsigned char* bytes, size_t length, uint64_t time100ns, bool key, const std::atomic<bool>* cancelled = nullptr) {
        const bool includeTables = first || key;
        // Округление сохраняет точные 750 тактов 90 кГц для каждого кадра 120 FPS.
        const uint64_t pts = (time100ns * 9 + 500) / 1000;
        const unsigned char header[14] = {
            0, 0, 1, 0xe0, 0, 0, 0x80, 0x80, 5,
            (unsigned char)(0x21 | ((pts >> 29) & 14)),
            (unsigned char)(pts >> 22),
            (unsigned char)(1 | ((pts >> 14) & 0xfe)),
            (unsigned char)(pts >> 7),
            (unsigned char)(1 | ((pts << 1) & 0xfe))
        };

        const size_t total = length + sizeof(header);
        const size_t firstPayload = (std::min)(total, (size_t)176);
        const size_t remaining = total - firstPayload;
        const size_t videoPackets = 1 + (remaining + 183) / 184;
        const size_t totalPackets = (includeTables ? 2 : 0) + videoPackets;

        batch.clear();
        batch.resize(totalPackets * 188);
        unsigned char* dst = batch.data();

        if (includeTables) {
            patPacket[3] = (unsigned char)(0x10 | (patCounter++ & 15));
            std::memcpy(dst, patPacket.data(), 188);
            dst += 188;
            pmtPacket[3] = (unsigned char)(0x10 | (pmtCounter++ & 15));
            std::memcpy(dst, pmtPacket.data(), 188);
            dst += 188;
        }

        size_t offset = 0;
        bool beginning = true;
        while (offset < total) {
            dst[0] = 0x47;
            dst[1] = (unsigned char)((beginning ? 0x40 : 0) | 1);
            dst[2] = 0;
            dst[3] = (unsigned char)(videoCounter++ & 15);

            const size_t payload = (std::min)(total - offset, (size_t)(beginning ? 176 : 184));
            size_t start = 4;
            if (beginning || payload < 184) {
                dst[3] |= 0x30;
                const size_t padding = 183 - payload;
                dst[4] = (unsigned char)padding;
                if (beginning) {
                    dst[5] = (unsigned char)(0x10 | (key ? 0x40 : 0) | (first ? 0x80 : 0));
                    dst[6] = (unsigned char)(pts >> 25);
                    dst[7] = (unsigned char)(pts >> 17);
                    dst[8] = (unsigned char)(pts >> 9);
                    dst[9] = (unsigned char)(pts >> 1);
                    dst[10] = (unsigned char)((pts << 7) | 0x7e);
                    dst[11] = 0;
                    if (padding > 7) std::memset(dst + 12, 0xff, padding - 7);
                } else if (padding > 0) {
                    dst[5] = 0;
                    if (padding > 1) std::memset(dst + 6, 0xff, padding - 1);
                }
                start += padding + 1;
            } else {
                dst[3] |= 0x10;
            }

            if (offset < sizeof(header)) {
                const size_t headerBytes = (std::min)(payload, sizeof(header) - offset);
                std::memcpy(dst + start, header + offset, headerBytes);
                if (payload > headerBytes)
                    std::memcpy(dst + start + headerBytes, bytes, payload - headerBytes);
            } else {
                std::memcpy(dst + start, bytes + (offset - sizeof(header)), payload);
            }

            dst += 188;
            offset += payload;
            beginning = false;
        }

        write(batch.data(), batch.size(), cancelled);
        first = false;
    }
};
