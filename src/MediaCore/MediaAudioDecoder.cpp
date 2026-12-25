#include "MediaCoreCommon.h"

extern "C" {

REWIND_MEDIA_API int32_t rewind_audio_decoder_open(
    const RewindAudioSourceSpec sources[REWIND_AUDIO_SLOT_COUNT],
    RewindAudioDecoder** out_decoder,
    char* error_buf,
    int32_t error_buf_size) {
    (void)sources;
    if (out_decoder) *out_decoder = nullptr;
    rewind_media::writeError(error_buf, error_buf_size, "Audio decoder is not implemented yet.");
    return REWIND_MEDIA_ERR_NOT_IMPL;
}

REWIND_MEDIA_API int32_t rewind_audio_decoder_seek(
    RewindAudioDecoder* decoder,
    double position_seconds,
    char* error_buf,
    int32_t error_buf_size) {
    (void)decoder;
    (void)position_seconds;
    rewind_media::writeError(error_buf, error_buf_size, "Audio decoder is not implemented yet.");
    return REWIND_MEDIA_ERR_NOT_IMPL;
}

REWIND_MEDIA_API int32_t rewind_audio_decoder_read_frames(
    RewindAudioDecoder* decoder,
    float* out_interleaved_6ch,
    int32_t max_frames,
    int32_t* out_frames,
    char* error_buf,
    int32_t error_buf_size) {
    (void)decoder;
    (void)out_interleaved_6ch;
    (void)max_frames;
    if (out_frames) *out_frames = 0;
    rewind_media::writeError(error_buf, error_buf_size, "Audio decoder is not implemented yet.");
    return REWIND_MEDIA_ERR_NOT_IMPL;
}

REWIND_MEDIA_API void rewind_audio_decoder_close(RewindAudioDecoder* decoder) {
    (void)decoder;
}

} // extern "C"
