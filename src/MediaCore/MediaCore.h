#pragma once
#include <stdint.h>

#ifdef REWIND_MEDIA_CORE_EXPORTS
#define REWIND_MEDIA_API __declspec(dllexport)
#else
#define REWIND_MEDIA_API __declspec(dllimport)
#endif

#ifdef __cplusplus
extern "C" {
#endif

enum RewindMediaStatus {
    REWIND_MEDIA_OK = 0,
    REWIND_MEDIA_EOF = 1,
    REWIND_MEDIA_ERR_INVALID_ARG = -1,
    REWIND_MEDIA_ERR_IO = -2,
    REWIND_MEDIA_ERR_FORMAT = -3,
    REWIND_MEDIA_ERR_CODEC = -4,
    REWIND_MEDIA_ERR_NO_FRAMES = -5,
    REWIND_MEDIA_ERR_NOT_IMPL = -6,
    REWIND_MEDIA_ERR_INTERNAL = -7
};

#define REWIND_MEDIA_ABI_VERSION 2
#define REWIND_AUDIO_SLOT_COUNT 3
#define REWIND_AUDIO_OUTPUT_CHANNELS 6
#define REWIND_AUDIO_SAMPLE_RATE 48000

enum RewindVideoCodec {
    REWIND_VIDEO_CODEC_H264 = 1,
    REWIND_VIDEO_CODEC_HEVC = 2,
    REWIND_VIDEO_CODEC_AV1 = 3
};

typedef struct RewindAudioSourceSpec {
    // UTF-8 file path, or NULL / empty string when this slot is silent.
    const char* file_utf8;
    // 0-based ordinal among audio streams inside file_utf8.
    int32_t audio_stream_ordinal;
} RewindAudioSourceSpec;

typedef struct RewindAudioDecoder RewindAudioDecoder;

typedef struct RewindProbeResult {
    int32_t decoded_frames;
    double first_frame_seconds;
} RewindProbeResult;

typedef struct RewindClipInfo {
    int32_t width;
    int32_t height;
    double fps;
    double duration_seconds;
    int32_t audio_stream_count;
    int32_t thumbnail_written;
} RewindClipInfo;

typedef struct RewindSegmentMuxer RewindSegmentMuxer;

typedef struct RewindMuxerAudioTrackSpec {
    // 0 = system, 1 = discord, 2 = microphone (channels [slot*2, slot*2+1] in 6ch PCM).
    int32_t source_slot;
    // UTF-8 stream title and handler_name (e.g. "system", "discord", "microphone").
    const char* name_utf8;
    // Target AAC bitrate in bits/sec (<= 0 defaults to 192000).
    int32_t bitrate;
} RewindMuxerAudioTrackSpec;

typedef struct RewindMuxerVideoTrackSpec {
    // RewindVideoCodec value (1=H264, 2=HEVC, 3=AV1).
    int32_t codec;
    int32_t width;
    int32_t height;
    int32_t fps;
    // Target segment duration in seconds (<= 0 defaults to 2).
    int32_t segment_seconds;
    // UTF-8 output directory where part%08d.mp4 files are written.
    const char* segment_dir_utf8;
} RewindMuxerVideoTrackSpec;

typedef struct RewindClosedSegmentInfo {
    int32_t track_index;
    int32_t sequence;
    double start_seconds;
    double end_seconds;
    int64_t bytes;
    const char* path_utf8;
} RewindClosedSegmentInfo;

// Invoked after the segment file is completely finalized and closed, without holding internal muxer locks.
typedef void (*RewindSegmentClosedCallback)(
    const RewindClosedSegmentInfo* segment,
    void* user_data);

typedef struct RewindMuxerStats {
    uint64_t encoded_video_frames;
    uint64_t encoded_audio_frames;
    double latest_media_seconds;
} RewindMuxerStats;

typedef struct RewindRemuxResult {
    double duration_seconds;
    int32_t width;
    int32_t height;
    double avg_fps;
    int32_t audio_stream_count;
    int64_t input_bytes;
    int64_t output_bytes;
    int32_t header_reserved;
} RewindRemuxResult;

REWIND_MEDIA_API int32_t rewind_media_version(void);

REWIND_MEDIA_API int32_t rewind_media_ffmpeg_versions(
    uint32_t* avutil_version,
    uint32_t* avcodec_version,
    uint32_t* avformat_version,
    uint32_t* swresample_version,
    uint32_t* swscale_version);

REWIND_MEDIA_API int32_t rewind_audio_decoder_open(
    const RewindAudioSourceSpec sources[REWIND_AUDIO_SLOT_COUNT],
    RewindAudioDecoder** out_decoder,
    char* error_buf,
    int32_t error_buf_size);

REWIND_MEDIA_API int32_t rewind_audio_decoder_seek(
    RewindAudioDecoder* decoder,
    double position_seconds,
    char* error_buf,
    int32_t error_buf_size);

// Writes interleaved 6-channel 48 kHz float32 PCM: [sysL, sysR, discL, discR, micL, micR] per frame.
REWIND_MEDIA_API int32_t rewind_audio_decoder_read_frames(
    RewindAudioDecoder* decoder,
    float* out_interleaved_6ch,
    int32_t max_frames,
    int32_t* out_frames,
    char* error_buf,
    int32_t error_buf_size);

REWIND_MEDIA_API void rewind_audio_decoder_close(RewindAudioDecoder* decoder);

REWIND_MEDIA_API int32_t rewind_media_probe_video(
    const char* file_utf8,
    double position_seconds,
    double window_seconds,
    RewindProbeResult* out_result,
    char* error_buf,
    int32_t error_buf_size);

REWIND_MEDIA_API int32_t rewind_media_inspect_clip(
    const char* file_utf8,
    const char* thumbnail_jpg_utf8,
    int32_t max_thumbnail_width,
    RewindClipInfo* out_info,
    char* error_buf,
    int32_t error_buf_size);

REWIND_MEDIA_API int32_t rewind_muxer_create(
    const RewindMuxerVideoTrackSpec* video_tracks,
    int32_t video_track_count,
    const RewindMuxerAudioTrackSpec* audio_tracks,
    int32_t audio_track_count,
    RewindSegmentClosedCallback on_segment_closed,
    void* callback_user_data,
    RewindSegmentMuxer** out_muxer,
    char* error_buf,
    int32_t error_buf_size);

// Pushes interleaved 6-channel 48 kHz float32 PCM: [sysL, sysR, discL, discR, micL, micR] per frame.
// pts_48khz is the monotonic sample index since session epoch (48000 ticks/sec).
REWIND_MEDIA_API int32_t rewind_muxer_push_audio_pcm(
    RewindSegmentMuxer* muxer,
    const float* interleaved_6ch,
    int32_t frame_count,
    int64_t pts_48khz,
    char* error_buf,
    int32_t error_buf_size);

// Pushes one compressed video frame (H.264/HEVC Annex-B or AV1 OBU) for track_index.
// pts_100ns is the monotonic 100ns QPC offset since session epoch.
REWIND_MEDIA_API int32_t rewind_muxer_push_video_packet(
    RewindSegmentMuxer* muxer,
    int32_t track_index,
    const uint8_t* data,
    int32_t size,
    int64_t pts_100ns,
    int32_t is_keyframe,
    char* error_buf,
    int32_t error_buf_size);

REWIND_MEDIA_API int32_t rewind_muxer_get_stats(
    RewindSegmentMuxer* muxer,
    RewindMuxerStats* out_stats);

// Flushes pending AAC frames and finalizes all open/closing segments (fires on_segment_closed).
REWIND_MEDIA_API int32_t rewind_muxer_finish(
    RewindSegmentMuxer* muxer,
    char* error_buf,
    int32_t error_buf_size);

REWIND_MEDIA_API void rewind_muxer_close(RewindSegmentMuxer* muxer);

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
    int32_t error_buf_size);

#ifdef __cplusplus
}
#endif
