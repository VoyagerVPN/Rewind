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

#define REWIND_MEDIA_ABI_VERSION 1
#define REWIND_AUDIO_SLOT_COUNT 3
#define REWIND_AUDIO_OUTPUT_CHANNELS 6
#define REWIND_AUDIO_SAMPLE_RATE 48000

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

#ifdef __cplusplus
}
#endif
