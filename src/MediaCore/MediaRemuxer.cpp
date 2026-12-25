#include "MediaCoreCommon.h"

extern "C" {

REWIND_MEDIA_API int32_t rewind_remux_segments(
    const char* const* segment_paths_utf8,
    int32_t segment_count,
    const char* destination_mp4_utf8,
    double target_duration_seconds,
    const char* comment_utf8,
    const char* const* audio_track_names_utf8,
    int32_t audio_track_count,
    int64_t reserve_moov_bytes,
    RewindRemuxResult* out_result,
    char* error_buf,
    int32_t error_buf_size) {
    (void)segment_paths_utf8;
    (void)segment_count;
    (void)destination_mp4_utf8;
    (void)target_duration_seconds;
    (void)comment_utf8;
    (void)audio_track_names_utf8;
    (void)audio_track_count;
    (void)reserve_moov_bytes;
    if (out_result) *out_result = {};
    rewind_media::writeError(error_buf, error_buf_size, "rewind_remux_segments is not implemented yet");
    return REWIND_MEDIA_ERR_NOT_IMPL;
}

} // extern "C"
