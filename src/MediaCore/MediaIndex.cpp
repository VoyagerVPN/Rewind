#include "MediaCoreCommon.h"

extern "C" {

REWIND_MEDIA_API int32_t rewind_media_inspect_clip(
    const char* file_utf8,
    const char* thumbnail_jpg_utf8,
    int32_t max_thumbnail_width,
    RewindClipInfo* out_info,
    char* error_buf,
    int32_t error_buf_size) {
    (void)file_utf8;
    (void)thumbnail_jpg_utf8;
    (void)max_thumbnail_width;
    if (out_info) {
        *out_info = {};
    }
    rewind_media::writeError(error_buf, error_buf_size, "Clip inspect is not implemented yet.");
    return REWIND_MEDIA_ERR_NOT_IMPL;
}

} // extern "C"
