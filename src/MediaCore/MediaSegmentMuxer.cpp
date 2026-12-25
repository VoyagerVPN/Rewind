#include "MediaCoreCommon.h"

extern "C" {

REWIND_MEDIA_API int32_t rewind_muxer_create(
    const RewindMuxerVideoTrackSpec* video_tracks,
    int32_t video_track_count,
    const RewindMuxerAudioTrackSpec* audio_tracks,
    int32_t audio_track_count,
    RewindSegmentClosedCallback on_segment_closed,
    void* callback_user_data,
    RewindSegmentMuxer** out_muxer,
    char* error_buf,
    int32_t error_buf_size) {
    (void)video_tracks;
    (void)video_track_count;
    (void)audio_tracks;
    (void)audio_track_count;
    (void)on_segment_closed;
    (void)callback_user_data;
    if (out_muxer) *out_muxer = nullptr;
    rewind_media::writeError(error_buf, error_buf_size, "rewind_muxer_create is not implemented yet");
    return REWIND_MEDIA_ERR_NOT_IMPL;
}

REWIND_MEDIA_API int32_t rewind_muxer_push_audio_pcm(
    RewindSegmentMuxer* muxer,
    const float* interleaved_6ch,
    int32_t frame_count,
    int64_t pts_48khz,
    char* error_buf,
    int32_t error_buf_size) {
    (void)muxer;
    (void)interleaved_6ch;
    (void)frame_count;
    (void)pts_48khz;
    rewind_media::writeError(error_buf, error_buf_size, "rewind_muxer_push_audio_pcm is not implemented yet");
    return REWIND_MEDIA_ERR_NOT_IMPL;
}

REWIND_MEDIA_API int32_t rewind_muxer_push_video_packet(
    RewindSegmentMuxer* muxer,
    int32_t track_index,
    const uint8_t* data,
    int32_t size,
    int64_t pts_100ns,
    int32_t is_keyframe,
    char* error_buf,
    int32_t error_buf_size) {
    (void)muxer;
    (void)track_index;
    (void)data;
    (void)size;
    (void)pts_100ns;
    (void)is_keyframe;
    rewind_media::writeError(error_buf, error_buf_size, "rewind_muxer_push_video_packet is not implemented yet");
    return REWIND_MEDIA_ERR_NOT_IMPL;
}

REWIND_MEDIA_API int32_t rewind_muxer_get_stats(
    RewindSegmentMuxer* muxer,
    RewindMuxerStats* out_stats) {
    (void)muxer;
    if (out_stats) *out_stats = {};
    return REWIND_MEDIA_ERR_NOT_IMPL;
}

REWIND_MEDIA_API int32_t rewind_muxer_finish(
    RewindSegmentMuxer* muxer,
    char* error_buf,
    int32_t error_buf_size) {
    (void)muxer;
    rewind_media::writeError(error_buf, error_buf_size, "rewind_muxer_finish is not implemented yet");
    return REWIND_MEDIA_ERR_NOT_IMPL;
}

REWIND_MEDIA_API void rewind_muxer_close(RewindSegmentMuxer* muxer) {
    (void)muxer;
}

} // extern "C"
