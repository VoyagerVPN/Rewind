#include "MediaCoreCommon.h"

extern "C" {

REWIND_MEDIA_API int32_t rewind_media_probe_video(
    const char* file_utf8,
    double position_seconds,
    double window_seconds,
    RewindProbeResult* out_result,
    char* error_buf,
    int32_t error_buf_size) {
    (void)file_utf8;
    (void)position_seconds;
    (void)window_seconds;
    if (out_result) {
        out_result->decoded_frames = 0;
        out_result->first_frame_seconds = 0.0;
    }
    rewind_media::writeError(error_buf, error_buf_size, "Video probe is not implemented yet.");
    return REWIND_MEDIA_ERR_NOT_IMPL;
}

} // extern "C"
