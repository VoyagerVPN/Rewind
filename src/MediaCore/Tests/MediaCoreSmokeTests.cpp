#include "MediaCore.h"
#include <cstdio>

extern "C" {
#include <libavcodec/avcodec.h>
}

int main() {
    if (rewind_media_version() != REWIND_MEDIA_ABI_VERSION) {
        std::fprintf(stderr, "Unexpected MediaCore ABI version: %d\n", rewind_media_version());
        return 1;
    }

    uint32_t avu = 0, avc = 0, avf = 0, swr = 0, sws = 0;
    if (rewind_media_ffmpeg_versions(&avu, &avc, &avf, &swr, &sws) != REWIND_MEDIA_OK) {
        std::fprintf(stderr, "rewind_media_ffmpeg_versions failed\n");
        return 1;
    }

    if ((avu >> 16) < 61 || (avc >> 16) < 63 || (avf >> 16) < 63 || (swr >> 16) < 7 || (sws >> 16) < 10) {
        std::fprintf(stderr, "Unexpected FFmpeg library versions: %u %u %u %u %u\n",
            avu >> 16, avc >> 16, avf >> 16, swr >> 16, sws >> 16);
        return 1;
    }

    // GPL-3.0-only compliance: libfdk_aac must never be linked, while LGPL native aac must be present.
    if (avcodec_find_encoder_by_name("libfdk_aac") != nullptr) {
        std::fprintf(stderr, "Forbidden non-GPL-compatible encoder libfdk_aac is enabled\n");
        return 1;
    }
    if (avcodec_find_encoder_by_name("aac") == nullptr) {
        std::fprintf(stderr, "Required LGPL native aac encoder is missing\n");
        return 1;
    }

    static_assert(sizeof(RewindMuxerAudioTrackSpec) == 24, "Unexpected RewindMuxerAudioTrackSpec ABI size");
    static_assert(sizeof(RewindMuxerVideoTrackSpec) == 32, "Unexpected RewindMuxerVideoTrackSpec ABI size");
    static_assert(sizeof(RewindClosedSegmentInfo) == 40, "Unexpected RewindClosedSegmentInfo ABI size");
    static_assert(sizeof(RewindMuxerStats) == 24, "Unexpected RewindMuxerStats ABI size");
    static_assert(sizeof(RewindRemuxResult) == 56, "Unexpected RewindRemuxResult ABI size");

    return 0;
}
